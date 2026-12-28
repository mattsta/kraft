"""kraft-release against a scratch repository built per test."""

from __future__ import annotations

import re
import subprocess
import tempfile
import unittest
from pathlib import Path

from kraft_release import cli, config, history, release


def sh(repo: Path, *args: str) -> str:
    return subprocess.run(["git", "-C", str(repo), *args], check=True,
                          capture_output=True, text=True).stdout.strip()


class ScratchRepo(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.repo = Path(self._tmp.name)
        sh(self.repo, "init", "-q", "-b", "next")
        sh(self.repo, "config", "user.email", "t@example.invalid")
        sh(self.repo, "config", "user.name", "t")
        self.write("src/lib.c", "int f(void) { return 1; }\n")
        self.write("docs/guide.md", "See the API.\n")
        self.write("docs/notes/handoff.md", "internal round R-1\n")
        self.write("internal/plan.md", "secret plan\n")
        self.write("release.toml", "\n".join([
            '[release]', 'source = "next"', 'branch = "main"',
            'message = "lib {date}"',
            '[strip]',
            'paths = ["docs/notes/handoff.md", "internal/", "release.toml"]',
            '[leaks]', "patterns = ['\\bR-\\d+\\b']", ""]))
        self.commit("first")
        self.commit_file("src/lib.c", "int f(void) { return 2; }\n", "second")
        self.cfg = config.load(self.repo / "release.toml")

    def tearDown(self):
        self._tmp.cleanup()

    def write(self, path: str, text: str) -> None:
        p = self.repo / path
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(text)

    def commit(self, msg: str) -> None:
        sh(self.repo, "add", "-A")
        sh(self.repo, "commit", "-q", "-m", msg)

    def commit_file(self, path: str, text: str, msg: str) -> None:
        self.write(path, text)
        self.commit(msg)

    def cut(self, **kw) -> release.Cut:
        p = release.plan(self.repo, self.cfg, "next")
        return release.cut(self.repo, self.cfg, p, kw.get("branch", "main"),
                           "lib release")


class ConfigTests(unittest.TestCase):
    def test_strip_rules(self):
        cfg = config.Config(strip=("a/b.md", "dir/"))
        self.assertTrue(cfg.stripped("a/b.md"))
        self.assertFalse(cfg.stripped("a/b.mdx"))
        self.assertTrue(cfg.stripped("dir/x/y.c"))
        self.assertFalse(cfg.stripped("dirt/x.c"))


class CutTests(ScratchRepo):
    def test_one_parentless_commit_without_stripped_paths(self):
        result = self.cut()
        self.assertTrue(result.changed)
        self.assertEqual(sh(self.repo, "rev-list", "--count", "main"), "1")
        files = sh(self.repo, "ls-tree", "-r", "--name-only", "main").split()
        self.assertEqual(sorted(files), ["docs/guide.md", "src/lib.c"])
        self.assertEqual(sh(self.repo, "show", "main:src/lib.c"),
                         "int f(void) { return 2; }")
        # The working tree and the checked-out branch are untouched.
        self.assertEqual(sh(self.repo, "symbolic-ref", "--short", "HEAD"),
                         "next")
        self.assertEqual(sh(self.repo, "status", "--porcelain"), "")

    def test_same_tree_writes_nothing(self):
        first = self.cut()
        again = self.cut()
        self.assertFalse(again.changed)
        self.assertEqual(again.commit, first.commit)

    def test_new_source_replaces_the_release_with_a_new_root(self):
        first = self.cut()
        self.commit_file("src/lib.c", "int f(void) { return 3; }\n", "third")
        second = self.cut()
        self.assertTrue(second.changed)
        self.assertEqual(second.previous, first.commit)
        self.assertEqual(sh(self.repo, "rev-list", "--count", "main"), "1")

    def test_a_checked_out_branch_is_refused(self):
        with self.assertRaises(release.ReleaseError):
            self.cut(branch="next")

    def test_a_leak_refuses_the_cut(self):
        self.commit_file("docs/guide.md", "Fixed in R-7.\n", "leak")
        with self.assertRaises(release.ReleaseError):
            self.cut()
        self.assertIsNone(release.rev(self.repo, "refs/heads/main"))


class LeakTests(ScratchRepo):
    def leaks(self) -> list[release.Leak]:
        p = release.plan(self.repo, self.cfg, "next")
        return release.scan(self.repo, self.cfg, p)

    def test_clean_tree(self):
        self.assertEqual(self.leaks(), [])

    def test_naming_a_stripped_file(self):
        self.commit_file("src/lib.c", "/* see handoff.md */\n", "leak")
        (leak,) = self.leaks()
        self.assertEqual((leak.path, leak.line), ("src/lib.c", 1))
        self.assertIn("handoff.md", leak.why)

    def test_a_pattern(self):
        self.commit_file("docs/guide.md", "ok\nas R-12 found\n", "leak")
        (leak,) = self.leaks()
        self.assertEqual((leak.path, leak.line), ("docs/guide.md", 2))

    def test_binary_files_are_not_read(self):
        (self.repo / "blob.bin").write_bytes(b"R-1\0handoff.md")
        self.commit("binary")
        self.assertEqual(self.leaks(), [])


class CliTests(ScratchRepo):
    def run_cli(self, *args: str) -> int:
        return cli.main(["--repo", str(self.repo), *args])

    def test_plan_exit_status(self):
        self.assertEqual(self.run_cli("plan"), 0)
        self.commit_file("docs/guide.md", "R-3\n", "leak")
        self.assertEqual(self.run_cli("plan"), 1)

    def test_cut_then_cut_again(self):
        self.assertEqual(self.run_cli("cut"), 0)
        tip = release.rev(self.repo, "refs/heads/main")
        self.assertEqual(self.run_cli("cut"), 0)
        self.assertEqual(release.rev(self.repo, "refs/heads/main"), tip)
        msg = sh(self.repo, "log", "-1", "--format=%s", "main")
        self.assertTrue(re.fullmatch(r"lib \d{4}-\d{2}-\d{2}", msg), msg)

    def test_verify_refuses_history(self):
        sh(self.repo, "branch", "main", "next")
        self.assertEqual(self.run_cli("verify"), 1)


HISTORY_TOML = "\n".join([
    '[release]', 'source = "next"', 'branch = "main"',
    '[strip]', 'paths = ["docs/internal.md", "release.toml"]',
    '[leaks]', r"patterns = ['(?i)\bregister\s+[A-Z]\d+', '\bB\d{2,4}\b']",
    '[history]', r"message_patterns = ['(?i)\bacme\b']",
    r"line_rules = [['\s*\((?i:register\s+)?B\d{2,4}\)', '']]",
    r"message_rules = [['(?i)\bacme\b', 'the embedder']]", ""])


class HistoryTests(unittest.TestCase):
    """A history whose old commits cite an embedder's ids; a hand-cleaned
    tip; the scrub carries the tip's wording back and removes the rest."""

    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.repo = Path(self._tmp.name)
        sh(self.repo, "init", "-q", "-b", "next")
        sh(self.repo, "config", "user.email", "t@example.invalid")
        sh(self.repo, "config", "user.name", "t")
        self.put("release.toml", HISTORY_TOML)
        self.put("docs/internal.md", "Internal: register B184 is fine here.\n")
        self.put("src/a.c", "int b(void) { return 1; } /* held (register B184) */\n"
                            "int B184 = 2; /* a code token is never rewritten */\n")
        self.put("src/b.c", "/* the B848 repair keeps the walk safe */\nint c;\n")
        self.commit("first, for acme")
        self.base = sh(self.repo, "rev-parse", "HEAD")
        # The hand-cleaned tip: src/b.c's comment reworded, src/a.c's
        # parenthetical left to the fallback rule.
        self.put("src/b.c", "/* this repair keeps the walk safe */\nint c;\n")
        self.commit("clean b.c by hand")
        self.cfg = config.load(self.repo / "release.toml")

    def tearDown(self):
        self._tmp.cleanup()

    def put(self, path: str, text: str) -> None:
        p = self.repo / path
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(text)

    def commit(self, msg: str) -> None:
        sh(self.repo, "add", "-A")
        sh(self.repo, "commit", "-q", "-m", msg)

    def test_check_finds_old_blobs_and_messages(self):
        hits, _, commits = history.check(self.repo, self.cfg,
                                         self.cfg.message_patterns)
        where = {h.where.split("@")[0] for h in hits}
        self.assertIn("src/a.c", where)
        self.assertIn("src/b.c", where, "the old b.c blob, before the hand clean")
        self.assertNotIn("docs/internal.md", where, "internal docs are exempt")
        self.assertTrue(any(h.where.startswith("commit ") for h in hits))
        self.assertEqual(commits, 2)

    def test_scrub_backports_falls_back_and_spares_code(self):
        tip_before = sh(self.repo, "show", "HEAD:src/b.c")
        rules = history.Rules(
            blocks=history.backport_blocks(self.repo, [(self.base, "HEAD")],
                                           self.cfg.leak_patterns),
            line_rules=list(self.cfg.line_rules),
            message_rules=list(self.cfg.message_rules),
            leak_patterns=self.cfg.leak_patterns, exempt=self.cfg)
        history.scrub(self.repo, rules)
        first = sh(self.repo, "rev-list", "--max-parents=0", "HEAD")
        self.assertEqual(sh(self.repo, "show", f"{first}:src/b.c"), tip_before,
                         "the tip's wording reached the first commit")
        a = sh(self.repo, "show", f"{first}:src/a.c")
        self.assertIn("/* held */", a, "the fallback removed the parenthetical")
        self.assertIn("int B184 = 2;", a, "code is never rewritten")
        self.assertIn("register B184 is fine here",
                      sh(self.repo, "show", f"{first}:docs/internal.md"))
        self.assertEqual(sh(self.repo, "log", "--format=%s", first),
                         "first, for the embedder")
        hits, _, _ = history.check(self.repo, self.cfg, self.cfg.message_patterns)
        self.assertEqual([h for h in hits if "int B184" not in h.line], [],
                         "nothing but the code token is left")
        self.assertEqual(len(history.commit_map(self.repo)), 2)

    def test_preview_proves_code_unchanged(self):
        rules = history.Rules(
            blocks=history.backport_blocks(self.repo, [(self.base, "HEAD")],
                                           self.cfg.leak_patterns),
            line_rules=list(self.cfg.line_rules),
            leak_patterns=self.cfg.leak_patterns, exempt=self.cfg)
        pv = history.preview(self.repo, rules)
        self.assertGreater(pv.rewritten, 0)
        self.assertEqual(pv.code_changed, [])
        # A rule that reaches code is caught.
        bad = history.Rules(line_rules=[(re.compile(r"int c;"), "int d;")],
                            leak_patterns=(re.compile("int c"),), exempt=self.cfg)
        bad.rewrite_text = lambda path, data: data.replace(b"int c;", b"int d;")
        self.assertTrue(history.preview(self.repo, bad).code_changed)

    def test_remap_text(self):
        mapping = {"aaaa111" + "0" * 33: "bbbb222" + "1" * 33,
                   "cccc333" + "0" * 33: "dddd444" + "1" * 33,
                   "cccc3339" + "0" * 32: "eeee555" + "1" * 33}
        text, moved = history.remap_text(
            "R-35 -> aaaa111; ambiguous cccc333; longer cccc3339; deadbee", mapping)
        self.assertEqual(text, "R-35 -> bbbb222; ambiguous cccc333; "
                               "longer eeee5551; deadbee")
        self.assertEqual(moved, 2)

    def test_code_only(self):
        a = 'int x = f("B12"); /* B12 */ // x\nint y;'
        b = 'int x = f("D-12"); /* gone */\nint y;'
        self.assertEqual(history.code_only(a), history.code_only(b))
        self.assertNotEqual(history.code_only(a), history.code_only("int x = g(); int y;"))

    def test_comment_and_string_context(self):
        line = 'x = f(B12); /* B12 */ y = "B12";'
        self.assertFalse(history.in_comment_or_string(line, line.index("B12"), False))
        self.assertTrue(history.in_comment_or_string(line, line.index("/* B12") + 3, False))
        self.assertTrue(history.in_comment_or_string(line, line.rindex("B12"), False))
        self.assertTrue(history.in_comment_or_string(" * B12 continues", 3, True))
        self.assertFalse(history.block_state_after("/* open", False) is False)


if __name__ == "__main__":
    unittest.main()
