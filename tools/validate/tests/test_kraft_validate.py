"""Tests for kraft-validate.  Run: uv run --project tools/validate python -m unittest discover -s tools/validate/tests"""

from __future__ import annotations

import json
import tempfile
import textwrap
import unittest
from pathlib import Path

from kraft_validate import cli, results, runner, suites
from kraft_validate.suites import Case, CaseSpec

REPO_SUITES = cli.DEFAULT_SUITES


def write_suite(tmp: Path, body: str) -> Path:
    p = tmp / "suites.toml"
    p.write_text(textwrap.dedent(body))
    return p


class SuiteFileTests(unittest.TestCase):
    def test_repository_suite_file_loads(self):
        suite = suites.load(REPO_SUITES)
        self.assertEqual(suite.levels[0], "smoke")
        self.assertTrue(any(s.tier == "sim" for s in suite.specs))
        self.assertTrue(any(s.tier == "process" for s in suite.specs))

    def test_levels_are_hierarchical(self):
        suite = suites.load(REPO_SUITES)
        smoke = {s.id for s in suites.select(suite, "smoke")}
        quick = {s.id for s in suites.select(suite, "quick")}
        standard = {s.id for s in suites.select(suite, "standard")}
        self.assertTrue(smoke < quick < standard)

    def test_filters(self):
        suite = suites.load(REPO_SUITES)
        tsan = suites.select(suite, "standard", profile="tsan")
        self.assertTrue(tsan and all(s.profile == "tsan" for s in tsan))
        sims = suites.select(suite, "quick", only="^sim")
        self.assertTrue(sims and all(s.id.startswith("sim") for s in sims))
        procs = suites.select(suite, "standard", tier="process")
        self.assertTrue(procs and all(s.tier == "process" for s in procs))

    def test_rejects_bad_definitions(self):
        bad = {
            "unknown level": 'level = "nope"',
            "unknown profile": 'profile = "nope"',
            "unknown tier": 'tier = "nope"',
        }
        for name, override in bad.items():
            with self.subTest(name), tempfile.TemporaryDirectory() as tmp:
                key = override.split(" ")[0]
                fields = {
                    "id": '"x"', "level": '"smoke"', "profile": '"debug"',
                    "tier": '"unit"', "cmd": '["true"]',
                }
                fields[key] = override.split(" = ")[1]
                body = 'levels = ["smoke"]\n[[case]]\n' + "\n".join(
                    f"{k} = {v}" for k, v in fields.items())
                with self.assertRaises(suites.SuiteError):
                    suites.load(write_suite(Path(tmp), body))

    def test_seeded_case_must_use_seed(self):
        with tempfile.TemporaryDirectory() as tmp:
            p = write_suite(Path(tmp), """
                levels = ["smoke"]
                [[case]]
                id = "x"
                level = "smoke"
                profile = "debug"
                tier = "fuzz"
                seeds = 2
                cmd = ["./tool"]
            """)
            with self.assertRaises(suites.SuiteError):
                suites.load(p)

    def test_duplicate_ids_rejected(self):
        with tempfile.TemporaryDirectory() as tmp:
            one = 'id = "x"\nlevel = "smoke"\nprofile = "debug"\ntier = "unit"\ncmd = ["t"]\n'
            p = write_suite(Path(tmp), f'levels = ["smoke"]\n[[case]]\n{one}[[case]]\n{one}')
            with self.assertRaises(suites.SuiteError):
                suites.load(p)


class ExpansionTests(unittest.TestCase):
    def spec(self, seeds: int, cmd=("./t", "-s", "{seed}", "{work}", "{port}")):
        return CaseSpec("t", "quick", "debug", "fuzz", seeds, 10, tuple(cmd))

    def test_seed_sweep_and_ids(self):
        cases = suites.expand([self.spec(3)], seed_base=100)
        self.assertEqual([c.id for c in cases], ["t@100", "t@101", "t@102"])

    def test_seed_override_sweeps_seeded_cases_only(self):
        cases = suites.expand([self.spec(2), self.spec(0, ("./t",))], seed_base=10,
                              seeds_override=5)
        self.assertEqual([c.id for c in cases],
                         ["t@10", "t@11", "t@12", "t@13", "t@14", "t"])

    def test_unseeded_case_runs_once(self):
        cases = suites.expand([self.spec(0, ("./t",))], seed_base=5)
        self.assertEqual([c.id for c in cases], ["t"])
        self.assertIsNone(cases[0].seed)

    def test_ports_are_private_per_case(self):
        cases = suites.expand([self.spec(4), self.spec(4)], seed_base=1)
        ports = [c.port for c in cases]
        self.assertEqual(len(set(ports)), len(ports))
        self.assertTrue(all(b - a >= suites.PORT_SPAN
                            for a, b in zip(sorted(ports), sorted(ports)[1:])))

    def test_placeholders_substituted(self):
        case = suites.expand([self.spec(1)], seed_base=7)[0]
        argv = case.argv(Path("/w"))
        self.assertEqual(argv, ["./t", "-s", "7", "/w", str(case.port)])


class RunnerTests(unittest.TestCase):
    def run_one(self, cmd, timeout=10):
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            (tmp / "build" / "src").mkdir(parents=True)
            spec = CaseSpec("c", "smoke", "debug", "unit", 0, timeout, tuple(cmd))
            case = Case(spec, None, suites.PORT_BASE)
            r = runner.run_case(case, run_id="r", run_dir=tmp / "run",
                                build_dir=tmp / "build")
            log = Path(r.log).read_text()
            return r, log

    def test_pass_fail_missing(self):
        self.assertEqual(self.run_one(["/usr/bin/true"])[0].status, runner.STATUS_PASS)
        r, _ = self.run_one(["/usr/bin/false"])
        self.assertEqual((r.status, r.exit), (runner.STATUS_FAIL, 1))
        self.assertEqual(self.run_one(["/nonexistent/tool"])[0].status,
                         runner.STATUS_MISSING)

    def test_timeout_kills_process_group(self):
        r, _ = self.run_one(["/bin/sh", "-c", "sleep 30 & sleep 30"], timeout=1)
        self.assertEqual(r.status, runner.STATUS_TIMEOUT)
        self.assertLess(r.duration_s, 10)

    def test_crash_is_distinguished_from_failure(self):
        r, _ = self.run_one(["/bin/sh", "-c", "kill -ABRT $$"])
        self.assertEqual(r.status, runner.STATUS_CRASH)

    def test_output_logged_and_artifacts_embedded(self):
        r, log = self.run_one(
            ["/bin/sh", "-c", 'echo hello; echo \'{"ok": true}\' > "$PWD/../../run/work/c/x.json"'])
        self.assertIn("hello", log)
        self.assertEqual(r.artifacts.get("x.json"), {"ok": True})
        self.assertIn("echo hello", r.replay)


class KnownDefectTests(unittest.TestCase):
    def run_known(self, cmd):
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            (tmp / "build" / "src").mkdir(parents=True)
            spec = CaseSpec("k", "smoke", "debug", "sim", 0, 10, tuple(cmd),
                            known_defect="V-999")
            return runner.run_case(Case(spec, None, suites.PORT_BASE), run_id="r",
                                   run_dir=tmp / "run", build_dir=tmp / "build")

    def test_failure_of_known_defect_is_known_fail(self):
        r = self.run_known(["/usr/bin/false"])
        self.assertEqual((r.status, r.known_defect), (runner.STATUS_KNOWN_FAIL, "V-999"))

    def test_pass_of_known_defect_is_flagged(self):
        self.assertEqual(self.run_known(["/usr/bin/true"]).status,
                         runner.STATUS_UNEXPECTED_PASS)

    def test_known_fail_does_not_fail_the_run(self):
        info = results.RunInfo("r", "quick", 1, False, 1, "c", "cc", {})
        ok = runner.CaseResult("r", "a", "a", "quick", "sim", "debug", None,
                               runner.STATUS_KNOWN_FAIL, 1, 0.1, "l", "x",
                               known_defect="V-1")
        bad = runner.CaseResult("r", "b", "b", "quick", "sim", "debug", None,
                                runner.STATUS_UNEXPECTED_PASS, 0, 0.1, "l", "x",
                                known_defect="V-2")
        self.assertTrue(results.summarize(info, [ok])["ok"])
        # unexpected_pass is reported but does not fail the run
        summary = results.summarize(info, [ok, bad])
        self.assertTrue(summary["ok"])
        self.assertIn("b", {x["id"] for x in summary["not_passing"]})

    def test_suite_field_parsed(self):
        with tempfile.TemporaryDirectory() as tmp:
            p = write_suite(Path(tmp), """
                levels = ["smoke"]
                [[case]]
                id = "x"
                level = "smoke"
                profile = "debug"
                tier = "sim"
                cmd = ["t"]
                known_defect = "D-15"
            """)
            self.assertEqual(suites.load(p).specs[0].known_defect, "D-15")


# A stand-in kraft-sim: writes sim.json from its -s/-R/--json arguments.
# Its trace digest changes from point DIVERGE_AT on when SIM_DIVERGE is set
# in its environment file (one per binary), and its readerIterations
# follows -R, which the comparison must ignore across reader counts.
FAKE_SIM = """#!/usr/bin/env python3
import json, os, sys
a = sys.argv[1:]
seed = int(a[a.index("-s") + 1]); readers = int(a[a.index("-R") + 1])
out = a[a.index("--json") + 1]
diverge = os.path.exists(os.path.join(os.path.dirname(sys.argv[0]), "DIVERGE"))
trace = [{"step": 10 * i, "us": 100 * i,
          "digest": "%016x" % (seed * 31 + i + (7 if diverge and i >= 3 else 0))}
         for i in range(6)]
json.dump({"tool": "kraft-sim", "seed": seed, "readers": readers,
           "passed": True, "failures": 0,
           "stats": {"readerIterations": readers * 100, "maxCommitIndex": 9},
           "trace": trace,
           "nodeDigest": [{"position": 0, "chainDigestAtCommit": 5 + (1 if diverge else 0)}]},
          open(out, "w"))
"""


class StaleCompilerTests(unittest.TestCase):
    def test_a_removed_or_changed_compiler_is_stale(self):
        from kraft_validate import build
        with tempfile.TemporaryDirectory() as tmp:
            d = Path(tmp)
            self.assertIsNone(build.stale_compiler(d, "cc"), "no cache")
            real = d / "clang-a"
            real.write_text("")
            (d / "CMakeCache.txt").write_text(f"CMAKE_C_COMPILER:FILEPATH={real}\n")
            self.assertIsNone(build.stale_compiler(d, str(real)), "same compiler")
            link = d / "clang"
            link.symlink_to(real)
            self.assertIsNone(build.stale_compiler(d, str(link)),
                              "a symlink to the same compiler is not a change")
            other = d / "clang-b"
            other.write_text("")
            self.assertEqual(build.stale_compiler(d, str(other)), str(real))
            (d / "CMakeCache.txt").write_text(
                "CMAKE_C_COMPILER:FILEPATH=/nowhere/clang-22\n")
            self.assertEqual(build.stale_compiler(d, str(real)), "/nowhere/clang-22",
                             "a removed compiler is stale")
            (d / "CMakeFiles").mkdir()
            build.drop_cache(d)
            self.assertFalse((d / "CMakeCache.txt").exists())
            self.assertFalse((d / "CMakeFiles").exists())


class DeterminismReplayTests(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.root = Path(self._tmp.name)
        self.suite = write_suite(self.root, """
            levels = ["smoke"]
            [[case]]
            id = "sim-x"
            level = "smoke"
            profile = "debug"
            tier = "sim"
            timeout = 30
            cmd = ["./kraft-sim", "-n", "3", "-R", "2", "-s", "{seed}", "--json", "{work}/sim.json"]
        """)

    def tearDown(self):
        self._tmp.cleanup()

    def sim(self, name: str, diverge: bool = False) -> Path:
        d = self.root / name
        d.mkdir()
        b = d / "kraft-sim"
        b.write_text(FAKE_SIM)
        b.chmod(0o755)
        if diverge:
            (d / "DIVERGE").write_text("")
        return b

    def run_cli(self, *args: str) -> tuple[int, dict]:
        out = self.root / "verdict.json"
        rc = cli.main(["--suites", str(self.suite), "--out", str(self.root / "out"),
                       "determinism", "sim-x", *args, "--json", str(out)])
        return rc, (json.loads(out.read_text()) if out.exists() else {})

    def test_agreeing_binaries_and_reader_counts(self):
        a, b = self.sim("a"), self.sim("b")
        rc, res = self.run_cli("--binary", str(a), "--binary", str(b),
                               "--seed", "1", "2", "--readers", "0,4")
        self.assertEqual(rc, 0)
        self.assertTrue(res["identical"])
        self.assertEqual(len(res["runs"]), 8)
        self.assertEqual(res["ignored"], ["readers", "stats.readerIterations"])

    def test_a_divergence_is_named_digests_first(self):
        a, b = self.sim("a"), self.sim("b", diverge=True)
        rc, res = self.run_cli("--binary", str(a), "--binary", str(b),
                               "--seed", "1", "--readers", "0")
        self.assertEqual(rc, 1)
        seed = res["bySeed"]["1"]
        self.assertEqual(seed["differences"][0]["field"], "nodeDigest.0.chainDigestAtCommit")
        self.assertEqual(seed["firstDifference"]["binary0/R0"], 5)
        self.assertEqual(seed["firstDifference"]["binary1/R0"], 6)
        self.assertEqual(seed["firstDivergence"], {"index": 3, "step": 30, "us": 300})

    def test_the_cases_readers_flag_is_replaced(self):
        spec = suites.load(self.suite).specs[0]
        from kraft_validate import determinism
        argv = determinism._sim_argv(spec, Path("/x/kraft-sim"), 7, 4, Path("/w"))
        self.assertEqual(argv, ["/x/kraft-sim", "-n", "3", "-s", "7",
                                "--json", "/w/sim.json", "-R", "4"])

    def test_launch_and_usage_errors_exit_2(self):
        rc, _ = self.run_cli("--binary", str(self.root / "missing"), "--seed", "1")
        self.assertEqual(rc, 2)
        rc, _ = self.run_cli("--binary", str(self.sim("a")), "--seed", "1",
                             "--profiles", "debug")
        self.assertEqual(rc, 2)
        rc, _ = self.run_cli("--seed", "1", "--readers", "4")
        self.assertEqual(rc, 2)


class ResultsTests(unittest.TestCase):
    def result(self, id, status, tier="fuzz"):
        return runner.CaseResult(
            run="r", id=id, case=id.split("@")[0], level="quick", tier=tier,
            profile="debug", seed=None, status=status, exit=0, duration_s=1.0,
            log=f"/logs/{id}.log", replay=f"cd x && ./{id}")

    def test_summary_and_files(self):
        info = results.RunInfo("r", "quick", 1, False, 2, "abc", "cc", {})
        res = [self.result("a", "pass"), self.result("b@1", "fail"),
               self.result("c", "build_failed", tier="unit")]
        with tempfile.TemporaryDirectory() as tmp:
            run_dir = Path(tmp) / "runs" / "r"
            summary = results.write(run_dir, info, res)
            self.assertFalse(summary["ok"])
            self.assertEqual(summary["passed"], 1)
            self.assertEqual(summary["by_tier"]["fuzz"], {"pass": 1, "fail": 1})
            self.assertEqual({x["id"] for x in summary["not_passing"]}, {"b@1", "c"})
            lines = (run_dir / "results.jsonl").read_text().splitlines()
            self.assertEqual([json.loads(l)["id"] for l in lines], ["a", "b@1", "c"])
            self.assertTrue((run_dir.parent / "latest").resolve() == run_dir.resolve())
            self.assertIn("not passing", (run_dir / "summary.txt").read_text())

    def test_report_shows_evidence(self):
        info = results.RunInfo("r", "quick", 1, False, 2, "abc", "cc", {})
        lin = self.result("lin@1", "fail", tier="process")
        lin.artifacts = {"lin.json.stats.json": {
            "invocations": 100, "completions": 0, "completedWrites": 0,
            "readsObservingWrites": 0, "vacuous": True,
            "failures": {"recv": 100, "send": 0}}}
        scen = self.result("scenario-failover", "fail", tier="process")
        scen.artifacts = {"scenario.json": {
            "scenario": "failover", "size": 5, "killed": [31001],
            "checks": {"a_new_leader_is_elected": True,
                       "no_unplanned_node_death": False},
            "dead_nodes": {"31000": {"exit": "signal SIGPIPE"}}}}
        with tempfile.TemporaryDirectory() as tmp:
            run_dir = Path(tmp) / "runs" / "r"
            results.write(run_dir, info, [self.result("a", "pass"), lin, scen])
            text = results.render_report(run_dir, only_not_passing=True)
            self.assertNotIn(" a  ", text)
            self.assertIn("completed 0/100", text)
            self.assertIn("VACUOUS", text)
            self.assertIn("{'recv': 100}", text)
            self.assertIn("failed ['no_unplanned_node_death']", text)
            self.assertIn("node 31000 died unplanned: signal SIGPIPE", text)

    def test_sim_evidence(self):
        line = results.evidence({"sim.json": {
            "tool": "kraft-sim", "seed": 7, "nodes": 5, "failures": 0,
            "stats": {"submitsAccepted": 9, "submitsTried": 10, "acked": 8,
                      "crashes": 2, "partitions": 1, "membershipTried": 3,
                      "maxCommitIndex": 40,
                      "kraftCounters": {"committedConflicts": 0,
                                        "voteRefusedNonMember": 4}}}})
        self.assertEqual(line, [
            "sim seed 7 n=5: failures 0, submits 9/10, acked 8, crashes 2, "
            "partitions 1, membership changes tried 3, max commit 40, "
            "kraft counters {'voteRefusedNonMember': 4}"])


if __name__ == "__main__":
    unittest.main()


class ClusterToolTests(unittest.TestCase):
    def test_reply_parser(self):
        import io
        from kraft_validate import cluster
        stream = io.BytesIO(b"+OK\r\n$5\r\nhello\r\n$-1\r\n:42\r\n"
                            b"-REDIRECT 25003\r\n-ERR nope\r\n")
        got = [cluster.read_reply(stream) for _ in range(6)]
        self.assertEqual([g["type"] for g in got],
                         ["ok", "bulk", "nil", "int", "redirect", "error"])
        self.assertEqual(got[1]["value"], "hello")
        self.assertEqual(got[4]["value"], 25003)

    def test_registry_round_trip_and_process_identity(self):
        import subprocess as sp
        from kraft_validate import cluster
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            argv = ["/bin/sleep", "30"]
            proc = sp.Popen(argv)
            try:
                rec = cluster.ClusterRecord(name="t", binary="/bin/sleep",
                                            created=1.0, state="running")
                rec.nodes.append(cluster.NodeRecord(
                    node_id=1, pid=proc.pid, argv=argv, listen="x",
                    client_port=1, log="l", started=1.0))
                rec.save(root)
                loaded = cluster.ClusterRecord.load(root, "t")
                self.assertEqual(loaded.nodes[0].pid, proc.pid)
                self.assertEqual(cluster.node_state(loaded.nodes[0]), "alive")
                # Same pid, different recorded argv: not ours.
                loaded.nodes[0].argv = ["/bin/sleep", "31"]
                self.assertEqual(cluster.node_state(loaded.nodes[0]), "replaced")
            finally:
                proc.kill()
                proc.wait()
            self.assertEqual(cluster.node_state(loaded.nodes[0]), "dead")
            self.assertEqual([r.name for r in cluster.list_clusters(root)], ["t"])

    def test_choose_base_port_skips_busy_ports(self):
        import socket as so
        from kraft_validate import cluster
        holder = so.socket()
        holder.bind(("127.0.0.1", 0))
        holder.listen(1)
        busy = holder.getsockname()[1]
        try:
            base = cluster.choose_base_port(3, busy, client_offset=100)
            ports = [base + i for i in range(3)]
            self.assertNotIn(busy, ports + [p + 100 for p in ports])
        finally:
            holder.close()


class DocsCheckTests(unittest.TestCase):
    def test_reports_missing_names_and_broken_links(self):
        from kraft_validate import docs
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp)
            (repo / "src").mkdir()
            (repo / "src" / "kraft.h").write_text(
                "bool kraftReal(void);\n#define KRAFT_REAL_FLAG 1\n")
            (repo / "docs").mkdir()
            (repo / "docs" / "ok.md").write_text("see [other](missing.md)\n")
            (repo / "README.md").write_text(
                "kraftReal() KRAFT_REAL_FLAG kraftInvented() "
                '#include "kraft.h" #include "gone.h" [ok](docs/ok.md)\n')
            reports = {r.path.name: r for r in docs.check(repo)}
            readme = reports["README.md"]
            self.assertEqual([n for _, n in readme.missing_idents], ["kraftInvented"])
            self.assertEqual([h for _, h in readme.missing_headers], ["gone.h"])
            self.assertEqual(readme.broken_links, [])
            self.assertEqual([t for _, t in reports["ok.md"].broken_links],
                             ["missing.md"])


class CrashReportTests(unittest.TestCase):
    """The .ips reader: signal, abort message, crashing-thread frames."""

    def test_parse_reduces_report_to_signal_message_and_stack(self):
        from kraft_validate import crashes
        header = {"app_name": "kraft-loopy", "pid": 42}
        body = {
            "pid": 42, "procName": "kraft-loopy",
            "exception": {"type": "EXC_CRASH", "signal": "SIGABRT"},
            "asi": {"libsystem_c.dylib": ["abort() called"]},
            "usedImages": [{"name": "libsystem_c.dylib"}, {"name": "kraft-loopy"}],
            "threads": [
                {"frames": [{"imageIndex": 1, "symbol": "idle"}]},
                {"triggered": True, "frames": [
                    {"imageIndex": 0, "symbol": "abort"},
                    {"imageIndex": 1, "symbol": "kraftStateDestruct",
                     "sourceFile": "kraft.c", "sourceLine": 6200},
                    {"imageIndex": 1, "imageOffset": 4096},
                ]},
            ],
        }
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "kraft-loopy-2026-11-04-000000.ips"
            path.write_text(json.dumps(header) + "\n" + json.dumps(body))
            r = crashes.parse_report(path)
            self.assertIsNotNone(r)
            self.assertEqual((r.pid, r.process, r.signal), (42, "kraft-loopy", "SIGABRT"))
            self.assertEqual(r.abort_messages, ["abort() called"])
            self.assertEqual(r.frames, [
                "libsystem_c.dylib: abort",
                "kraft-loopy: kraftStateDestruct (kraft.c:6200)",
                "kraft-loopy: +0x1000",
            ])
            self.assertIn("SIGABRT", r.render())

    def test_parse_rejects_non_reports(self):
        from kraft_validate import crashes
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "x.ips"
            path.write_text("not json")
            self.assertIsNone(crashes.parse_report(path))


class StrayTests(unittest.TestCase):
    """Only orphaned, unregistered processes of this repo are strays."""

    def test_rule(self):
        from unittest import mock
        from kraft_validate import cluster
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp) / "repo"
            exe = repo / "build-validate/debug/src/loopy-demo/kraft-loopy"
            ps = "\n".join([
                f"101 1 {exe} --listen 127.0.0.1:1",        # stray
                f"102 555 {exe} --listen 127.0.0.1:2",      # has a parent
                f"103 1 {exe} --listen 127.0.0.1:3",        # registered
                "104 1 /elsewhere/kraft-loopy --listen x",  # not this repo
                "105 1 /usr/bin/other --flag",              # not kraft-loopy
            ])
            node = mock.Mock(pid=103)
            rec = mock.Mock(nodes=[node])
            with mock.patch.object(cluster.subprocess, "run",
                                   return_value=mock.Mock(stdout=ps)), \
                 mock.patch.object(cluster, "list_clusters", return_value=[rec]), \
                 mock.patch.object(cluster, "node_state", return_value="alive"):
                found = cluster.strays(Path(tmp) / "clusters", repo)
            self.assertEqual([s["pid"] for s in found], [101])


class DocsCommandTests(unittest.TestCase):
    """Documented commands are checked against the real parsers."""

    def test_commands(self):
        from kraft_validate import cli
        from kraft_validate import docs as d
        with tempfile.TemporaryDirectory() as tmp:
            md = Path(tmp) / "x.md"
            md.write_text(textwrap.dedent("""\
                Run `kraft-validate cluster` to see the commands.
                ```
                uv run --project tools/validate kraft-validate cluster smoke
                uv run --project tools/validate kraft-validate cluster scenario failover --size 5
                uv run --project tools/validate kraft-validate run quick --only '^sim'
                ./kraft-sim -n 5 --json out.json --no-such-flag
                kraft-validate cluster start|status|stop
                ```
                """))
            problems = d.check_commands(md, {"kraft-sim": {"json"}}, cli.parser())
            lines = {line for line, _ in problems}
            texts = " ".join(t for _, t in problems)
            self.assertEqual(lines, {3, 6})          # only the two broken ones
            self.assertIn("invalid choice: 'smoke'", texts)
            self.assertIn("kraft-sim: no option --no-such-flag", texts)

    def test_executable_options_from_sources(self):
        from kraft_validate import docs as d
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "tool.c"
            src.write_text('if (!strcmp(a, "--alpha")) {}\n'
                           'static struct option o[] = {{"beta", 1, 0, 0}};\n')
            self.assertEqual(d.executable_options([src]), {"alpha", "beta"})


class WorkflowCommandTests(unittest.TestCase):
    def test_ci_commands_are_parsed(self):
        from kraft_validate import cli
        from kraft_validate import docs as d
        with tempfile.TemporaryDirectory() as tmp:
            wf = Path(tmp) / ".github" / "workflows"
            wf.mkdir(parents=True)
            (wf / "ci.yml").write_text(textwrap.dedent("""\
                steps:
                  - name: kraft-validate unit tests
                    run: uv run --project tools/validate kraft-validate docs-check --verbose
                  - run: uv run --project tools/validate kraft-validate cluster smoke
                  - run: uv run --project tools/validate kraft-validate run "$LEVEL" --profile ${{ matrix.profile }}
                """))
            (r,) = d.check_workflows(Path(tmp), cli.parser())
            self.assertEqual([line for line, _ in r.bad_commands], [4])


class DeterminismTests(unittest.TestCase):
    def test_differences_lists_only_fields_that_differ(self):
        from kraft_validate import determinism as d
        reports = {
            "debug": {"seed": 7, "stats": {"acked": 10, "reader": 100},
                      "list": [1, 2]},
            "release": {"seed": 7, "stats": {"acked": 10, "reader": 250},
                        "list": [1, 3]},
        }
        diffs = d.differences(reports)
        self.assertEqual([x["field"] for x in diffs], ["list.1", "stats.reader"])
        self.assertEqual(diffs[1]["values"], {"debug": 100, "release": 250})

    def test_absent_field_counts_as_a_difference(self):
        from kraft_validate import determinism as d
        diffs = d.differences({"a": {"x": 1}, "b": {"x": 1, "y": 2}})
        self.assertEqual(diffs, [{"field": "y",
                                  "values": {"a": "<absent>", "b": 2}}])


class SanitizerScanTests(unittest.TestCase):
    """A scenario fails on a sanitizer report in any node's log."""

    def _node(self, tmp: Path, node_id: int, text: str):
        from kraft_validate.cluster import NodeRecord
        log = tmp / f"node{node_id}.log"
        log.write_text(text)
        return NodeRecord(node_id=node_id, pid=0, argv=[], listen="",
                          client_port=0, log=str(log), started=0.0)

    def test_reports_are_found_and_quoted_per_node(self):
        from kraft_validate import scenarios
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            clean = self._node(tmp, 1, "[APPLY] Applied index=3\n")
            tsan = self._node(tmp, 2, "ok\nWARNING: ThreadSanitizer: data race"
                                      " (pid=1)\n  Write of size 8\n")
            ubsan = self._node(tmp, 3, "x.c:9:3: runtime error: signed "
                                       "integer overflow\n")
            deadly = self._node(tmp, 4, "==1==ERROR: ThreadSanitizer: SEGV "
                                        "on unknown address\n")
            found = scenarios.sanitizer_reports([clean, tsan, ubsan, deadly])
        self.assertNotIn(1, found)
        self.assertIn("data race", found[2][0])
        self.assertIn("Write of size 8", found[2][0])
        self.assertIn("integer overflow", found[3][0])
        self.assertIn("SEGV", found[4][0])

    def test_a_missing_log_is_not_a_report(self):
        from kraft_validate import scenarios
        from kraft_validate.cluster import NodeRecord
        gone = NodeRecord(node_id=9, pid=0, argv=[], listen="", client_port=0,
                          log="/nonexistent/node9.log", started=0.0)
        self.assertEqual(scenarios.sanitizer_reports([gone]), {})
