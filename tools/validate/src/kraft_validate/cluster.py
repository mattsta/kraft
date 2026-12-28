"""Operate local kraft-loopy clusters: start, inspect, talk to, stop.

Every cluster this module starts is recorded in a registry file,
`<root>/<name>/cluster.json`, naming each node's pid, exact argv, ports, log
file and start time.  Every later operation reads the registry and proves a
pid is still the process it launched (same pid AND same argv) before it
signals or reports it, so a reused pid is never mistaken for a node.
Nothing is found by grepping the process table.

Commands (see `kraft-validate cluster --help`):
    start   launch N nodes, wait for their client ports, record the registry
    status  report each node: alive / dead / replaced, ports, log
    client  send commands to one node's client port over one connection
    stop    signal the recorded, verified processes; mark the registry stopped
    list    every registered cluster and its state
    kill / pause / resume   inject a fault into one verified node
    logs    the tail of one node's log
    strays  this repository's kraft-loopy processes that nothing owns
    scenario  run a named end-to-end scenario (scenarios.py)
"""

from __future__ import annotations

import json
import os
import platform
import signal
import socket
import subprocess
import time
from dataclasses import asdict, dataclass, field
from pathlib import Path

from kraft_validate import crashes

REGISTRY = "cluster.json"

# Nodes this process launched, by pid.  Only a parent can collect a child's
# exit status, which is the one piece of evidence a death without a crash
# report leaves (a signal whose default action is to terminate quietly,
# such as SIGPIPE, or an exit code).
_CHILDREN: dict[int, subprocess.Popen] = {}


class ClusterError(RuntimeError):
    pass


# ---------------------------------------------------------------- registry


@dataclass
class NodeRecord:
    node_id: int  # kraft-loopy names a node by its listen port
    pid: int
    argv: list[str]
    listen: str
    client_port: int
    log: str
    started: float


@dataclass
class ClusterRecord:
    name: str
    binary: str
    created: float
    state: str  # running | stopped
    nodes: list[NodeRecord] = field(default_factory=list)

    @staticmethod
    def path(root: Path, name: str) -> Path:
        return root / name / REGISTRY

    def save(self, root: Path) -> Path:
        p = self.path(root, self.name)
        p.parent.mkdir(parents=True, exist_ok=True)
        tmp = p.with_suffix(".tmp")
        tmp.write_text(json.dumps(asdict(self), indent=2) + "\n")
        tmp.replace(p)
        return p

    @classmethod
    def load(cls, root: Path, name: str) -> "ClusterRecord":
        p = cls.path(root, name)
        if not p.exists():
            raise ClusterError(f"no cluster named {name!r} under {root}")
        data = json.loads(p.read_text())
        data["nodes"] = [NodeRecord(**n) for n in data["nodes"]]
        return cls(**data)


def list_clusters(root: Path) -> list[ClusterRecord]:
    out = []
    if root.exists():
        for p in sorted(root.glob(f"*/{REGISTRY}")):
            try:
                out.append(ClusterRecord.load(root, p.parent.name))
            except (ClusterError, json.JSONDecodeError, TypeError):
                continue
    return out


# ---------------------------------------------------------------- processes


def process_argv(pid: int) -> list[str] | None:
    """The live argv of `pid`, or None when no such process exists."""
    if pid <= 1:
        return None
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return None
    except PermissionError:
        pass  # exists, owned by someone else: ps will show it
    r = subprocess.run(["ps", "-o", "args=", "-p", str(pid)],
                       capture_output=True, text=True)
    line = r.stdout.strip()
    return line.split() if line else None


def node_state(node: NodeRecord) -> str:
    """alive: our process; dead: gone; replaced: the pid is someone else."""
    proc = _CHILDREN.get(node.pid)
    if proc is not None and proc.poll() is not None:
        return "dead"  # our child, reaped: its exit status is kept
    live = process_argv(node.pid)
    if live is None:
        return "dead"
    return "alive" if live == node.argv else "replaced"


def port_free(port: int, host: str = "127.0.0.1") -> bool:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        try:
            s.bind((host, port))
        except OSError:
            return False
    return True


def port_accepts(port: int, host: str = "127.0.0.1") -> bool:
    try:
        with socket.create_connection((host, port), timeout=0.3):
            return True
    except OSError:
        return False


def choose_base_port(size: int, start: int, client_offset: int,
                     span: int = 2000) -> int:
    """The first base >= start where every node and client port is free."""
    for base in range(start, start + span, 10):
        ports = [base + i for i in range(size)]
        ports += [p + client_offset for p in ports]
        if all(port_free(p) for p in ports):
            return base
    raise ClusterError(f"no free port range of {size} nodes near {start}")


# ---------------------------------------------------------------- client


def _read_line(sock_file) -> str:
    line = sock_file.readline()
    if not line:
        raise ClusterError("connection closed by the node")
    return line.decode(errors="replace").rstrip("\r\n")


def read_reply(sock_file) -> dict:
    """One reply of the client API's Redis-like protocol, as a dict."""
    line = _read_line(sock_file)
    kind, rest = line[:1], line[1:]
    if kind == "+":
        return {"type": "ok", "value": rest}
    if kind == ":":
        return {"type": "int", "value": int(rest)}
    if kind == "$":
        n = int(rest)
        if n < 0:
            return {"type": "nil", "value": None}
        data = sock_file.read(n + 2)
        return {"type": "bulk", "value": data[:n].decode(errors="replace")}
    if kind == "-":
        if rest.startswith("REDIRECT"):
            parts = rest.split()
            leader = int(parts[1]) if len(parts) > 1 else 0
            return {"type": "redirect", "value": leader}
        return {"type": "error", "value": rest}
    return {"type": "unknown", "value": line}


def client_session(port: int, commands: list[str], timeout: float = 3.0,
                   host: str = "127.0.0.1") -> list[dict]:
    """Send each command on ONE open connection and read its reply before
    the next.  (Half-closing after writing everything at once can make the
    node drop the connection before it answers.)"""
    replies = []
    with socket.create_connection((host, port), timeout=timeout) as s:
        f = s.makefile("rb")
        for cmd in commands:
            s.sendall(cmd.encode() + b"\r\n")
            try:
                reply = read_reply(f)
            except (TimeoutError, socket.timeout):
                reply = {"type": "timeout", "value": None}
            reply["command"] = cmd
            replies.append(reply)
    return replies


# ---------------------------------------------------------------- lifecycle


def start(root: Path, name: str, binary: Path, size: int, *,
          base_port: int | None = None, client_offset: int = 100,
          ready_timeout: float = 15.0, extra_args: list[str] | None = None,
          log=print) -> ClusterRecord:
    if not binary.exists():
        raise ClusterError(f"kraft-loopy not built: {binary}")
    existing = ClusterRecord.path(root, name)
    if existing.exists():
        rec = ClusterRecord.load(root, name)
        if any(node_state(n) == "alive" for n in rec.nodes):
            raise ClusterError(f"cluster {name!r} is already running "
                               f"(stop it first)")
    base = base_port or choose_base_port(size, 25000, client_offset)
    ports = [base + i for i in range(size)]
    busy = [p for p in ports + [p + client_offset for p in ports]
            if not port_free(p)]
    if busy:
        raise ClusterError(f"ports already in use: {busy}")

    cdir = root / name
    (cdir / "logs").mkdir(parents=True, exist_ok=True)
    members = ",".join(f"127.0.0.1:{p}" for p in ports)
    rec = ClusterRecord(name=name, binary=str(binary), created=time.time(),
                        state="running")
    for p in ports:
        data = cdir / "data" / f"node{p}"
        data.mkdir(parents=True, exist_ok=True)
        argv = [str(binary), "--listen", f"127.0.0.1:{p}",
                "--client", str(p + client_offset), "--daemon",
                "--data", str(data), "--cluster", members,
                *(extra_args or [])]
        logf = cdir / "logs" / f"node{p}.log"
        with logf.open("w") as fh:
            proc = subprocess.Popen(argv, stdout=fh, stderr=subprocess.STDOUT,
                                    stdin=subprocess.DEVNULL,
                                    start_new_session=True)
        _CHILDREN[proc.pid] = proc
        rec.nodes.append(NodeRecord(node_id=p, pid=proc.pid, argv=argv,
                                    listen=f"127.0.0.1:{p}",
                                    client_port=p + client_offset,
                                    log=str(logf), started=time.time()))
    rec.save(root)
    log(f"cluster {name}: {size} nodes on ports {ports[0]}..{ports[-1]}, "
        f"registry {ClusterRecord.path(root, name)}")

    deadline = time.monotonic() + ready_timeout
    pending = {n.node_id for n in rec.nodes}
    while pending and time.monotonic() < deadline:
        for n in rec.nodes:
            if n.node_id in pending and port_accepts(n.client_port):
                pending.discard(n.node_id)
        time.sleep(0.1)
    if pending:
        log(f"cluster {name}: client ports not ready after {ready_timeout}s "
            f"for nodes {sorted(pending)} (registry kept; see their logs)")
        for n in rec.nodes:
            if n.node_id in pending and node_state(n) == "alive":
                out = capture_stacks(n)
                log(f"cluster {name}: node {n.node_id} is alive but not "
                    f"serving; stacks captured to {out}")
    return rec


def capture_stacks(node: NodeRecord) -> Path:
    """Thread stacks of a live node, next to its log: the evidence that
    tells a slow start from a hang."""
    out = Path(node.log).with_suffix(".stacks.txt")
    if platform.system() == "Darwin":
        cmd = ["sample", str(node.pid), "2", "-mayDie", "-file", str(out)]
    else:
        cmd = ["gdb", "-p", str(node.pid), "-batch", "-ex",
               "thread apply all bt"]
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=60)
        if not out.exists():
            out.write_text(r.stdout + r.stderr)
    except (OSError, subprocess.TimeoutExpired) as exc:
        out.write_text(f"stack capture failed: {exc}\n")
    return out


def exit_status(node: NodeRecord) -> str | None:
    """How a node this process launched ended: "signal SIGPIPE", "exit 0",
    ...; None when it is not our child or has not ended."""
    proc = _CHILDREN.get(node.pid)
    if proc is None or proc.poll() is None:
        return None
    rc = proc.returncode
    if rc < 0:
        try:
            return f"signal {signal.Signals(-rc).name}"
        except ValueError:
            return f"signal {-rc}"
    return f"exit {rc}"


def explain_death(node: NodeRecord, wait: float = 5.0) -> dict | None:
    """Why a node died: its exit status when this process launched it, and
    the operating system's crash report when one exists (summarised next to
    the node's log as <log>.crash.txt).  The report appears a moment after
    the death, so this waits up to ``wait`` seconds for one -- unless the
    exit status already shows a death that leaves no report."""
    status_ = exit_status(node)
    if status_ and not status_.startswith(("signal SIGSEGV", "signal SIGABRT",
                                           "signal SIGBUS", "signal SIGILL",
                                           "signal SIGTRAP", "signal SIGFPE")):
        wait = 0
    process = Path(node.argv[0]).name
    deadline = time.monotonic() + wait
    while True:
        report = crashes.find_report(node.pid, process, node.started)
        if report or time.monotonic() >= deadline:
            break
        time.sleep(0.5)
    if report is None:
        return {"exit": status_, "log_tail": tail_log(node, 8)} if status_ \
            else None
    out = Path(node.log).with_suffix(".crash.txt")
    out.write_text(report.render())
    return {"exit": status_, "signal": report.signal,
            "messages": report.abort_messages,
            "top_frames": report.frames[:8], "summary": str(out),
            "report": str(report.path)}


def status(root: Path, name: str) -> dict:
    rec = ClusterRecord.load(root, name)
    nodes = []
    for n in rec.nodes:
        st = node_state(n)
        nodes.append({"node_id": n.node_id, "pid": n.pid, "state": st,
                      "listen": n.listen, "client_port": n.client_port,
                      "client_accepting": st == "alive"
                      and port_accepts(n.client_port),
                      "log": n.log})
        if st == "dead" and rec.state != "stopped":
            nodes[-1]["crash"] = explain_death(n, wait=0)
    return {"name": rec.name, "registry_state": rec.state,
            "binary": rec.binary, "nodes": nodes}


def stop(root: Path, name: str, grace: float = 3.0, log=print,
         expected_dead: set[int] = frozenset()) -> dict:
    rec = ClusterRecord.load(root, name)
    outcome = {}
    ours = [n for n in rec.nodes if node_state(n) == "alive"]
    for n in ours:
        os.killpg(n.pid, signal.SIGTERM) if _is_group_leader(n.pid) else \
            os.kill(n.pid, signal.SIGTERM)
    deadline = time.monotonic() + grace
    while time.monotonic() < deadline and any(
            node_state(n) == "alive" for n in ours):
        time.sleep(0.1)
    for n in rec.nodes:
        st = node_state(n)
        if st == "alive":
            os.kill(n.pid, signal.SIGKILL)
            outcome[n.node_id] = "killed"
        else:
            outcome[n.node_id] = "stopped" if n in ours else st
            if (st == "dead" and n not in ours and rec.state != "stopped"
                    and n.node_id not in expected_dead):
                crash = explain_death(n)
                if crash:
                    log(f"cluster {name}: node {n.node_id} died before stop: "
                        f"{crash.get('signal') or crash.get('exit')}, "
                        f"see {crash.get('summary') or n.log}")
    rec.state = "stopped"
    rec.save(root)
    log(f"cluster {name}: {outcome}")
    return outcome


def _is_group_leader(pid: int) -> bool:
    try:
        return os.getpgid(pid) == pid
    except ProcessLookupError:
        return False


PROBE_KEY = "__kraft_validate_probe__"


def find_leader(rec: ClusterRecord, timeout: float = 3.0) -> NodeRecord | None:
    """The node that accepts a write, or None.  Only an acceptance counts: a
    follower's -REDIRECT is used to ask the named node first, but right
    after a crash it can still name the dead leader."""
    by_id = {n.node_id: n for n in rec.nodes}
    order = [n for n in rec.nodes if node_state(n) == "alive"]
    asked: set[int] = set()
    while order:
        n = order.pop(0)
        if n.node_id in asked:
            continue
        asked.add(n.node_id)
        try:
            r = client_session(n.client_port, [f"SET {PROBE_KEY} 1"],
                               timeout=timeout)[0]
        except OSError:
            continue
        if r["type"] == "ok":
            return n
        hint = by_id.get(r["value"]) if r["type"] == "redirect" else None
        if hint is not None and hint.node_id not in asked \
                and node_state(hint) == "alive":
            order.insert(0, hint)
    return None


# ---------------------------------------------------------------- strays


def _process_cwd(pid: int) -> Path | None:
    r = subprocess.run(["lsof", "-a", "-p", str(pid), "-d", "cwd", "-Fn"],
                       capture_output=True, text=True)
    for line in r.stdout.splitlines():
        if line.startswith("n"):
            return Path(line[1:])
    return None


def strays(root: Path, repo: Path, process: str = "kraft-loopy") -> list[dict]:
    """Processes of this repository's builds that nothing owns.

    A node is owned while a cluster registry records it alive, or while it
    has a live parent (a harness such as kraft-linearizability is
    responsible for its own children).  Anything else running a ``process``
    binary from under ``repo`` is a stray: left behind by a run that was
    killed, or by a script that daemonized it.  Strays hold ports, talk to
    whatever later binds their peers' ports, and crash into later runs."""
    registered = {n.pid for rec in list_clusters(root) for n in rec.nodes
                  if node_state(n) == "alive"}
    r = subprocess.run(["ps", "-axo", "pid=,ppid=,args="],
                       capture_output=True, text=True)
    found = []
    for line in r.stdout.splitlines():
        parts = line.split()
        if len(parts) < 3 or Path(parts[2]).name != process:
            continue
        pid, ppid, argv = int(parts[0]), int(parts[1]), parts[2:]
        if pid in registered or ppid != 1:
            continue
        exe = Path(argv[0])
        if not exe.is_absolute():
            cwd = _process_cwd(pid)
            if cwd is None:
                continue
            exe = cwd / exe
        try:
            exe.resolve().relative_to(repo.resolve())
        except ValueError:
            continue  # someone else's binary
        found.append({"pid": pid, "argv": argv, "exe": str(exe.resolve())})
    return found


def stop_strays(found: list[dict], grace: float = 3.0, log=print) -> dict:
    """Stop the strays ``strays`` reported, re-checking each one's argv
    before every signal so a recycled pid is never touched."""
    def ours(s):
        return process_argv(s["pid"]) == s["argv"]

    live = [s for s in found if ours(s)]
    for s in live:
        os.kill(s["pid"], signal.SIGTERM)
    deadline = time.monotonic() + grace
    while time.monotonic() < deadline and any(ours(s) for s in live):
        time.sleep(0.1)
    outcome = {}
    for s in live:
        if ours(s):
            os.kill(s["pid"], signal.SIGKILL)
            outcome[s["pid"]] = "killed"
        else:
            outcome[s["pid"]] = "stopped"
    log(f"strays: {outcome}")
    return outcome


# ---------------------------------------------------------------- node faults

NODE_SIGNALS = {
    "kill": signal.SIGKILL,   # crash: no shutdown path runs
    "pause": signal.SIGSTOP,  # a process that stops answering, then
    "resume": signal.SIGCONT, # comes back with stale beliefs
}


def node_by_id(rec: ClusterRecord, node: str | int,
               leader_wait: float = 15.0) -> NodeRecord:
    """A node by id (its port), "leader", or 0 for the first."""
    if str(node) == "leader":
        # An election may be in progress (after a kill or a pause): wait
        # for one to finish rather than fail on the first pass.
        deadline = time.monotonic() + leader_wait
        while True:
            found = find_leader(rec, timeout=2.0)
            if found is not None:
                return found
            if time.monotonic() >= deadline:
                raise ClusterError(f"cluster {rec.name}: no node accepted a "
                                   f"write within {leader_wait:g}s")
            time.sleep(0.25)
    if str(node) == "0":
        return rec.nodes[0]
    for n in rec.nodes:
        if str(n.node_id) == str(node):
            return n
    raise ClusterError(f"no node {node} in {rec.name}")


def signal_node(root: Path, name: str, node: str | int, op: str,
                log=print) -> NodeRecord:
    """Inject one fault into one verified node: kill, pause or resume.
    The registry records paused nodes, so status can say so."""
    rec = ClusterRecord.load(root, name)
    n = node_by_id(rec, node)
    if node_state(n) != "alive":
        raise ClusterError(f"node {n.node_id} is {node_state(n)}, not ours "
                           f"to signal")
    os.kill(n.pid, NODE_SIGNALS[op])
    log(f"cluster {name}: {op} node {n.node_id} (pid {n.pid})")
    return n


def tail_log(node: NodeRecord, lines: int = 40) -> list[str]:
    path = Path(node.log)
    if not path.exists():
        return []
    return path.read_text(errors="replace").splitlines()[-lines:]
