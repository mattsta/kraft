"""Named end-to-end scenarios against a real kraft-loopy cluster.

Each scenario starts its own cluster (registry-backed, see cluster.py),
drives it through the client API and injected node faults, records every
step and check, writes ``scenario-<name>.json`` beside the registry, and
always stops what it started.  A scenario passes only when every check
holds and no node died that the scenario did not kill on purpose; a node
that did die gets its crash report summarised (cluster.explain_death).

    smoke         elect; exactly one node accepts a write, the others
                  redirect to it, the leader reads it back
    client-api    SET / GET / INCR / DEL semantics on the leader
    admin         STATUS, INFO and SNAPSHOT answer with their fields
    failover      crash the leader: a new one is elected and still holds
                  every acknowledged write
    pause-leader  freeze the leader until a new one is elected, then thaw
                  it: the old leader must stop accepting writes, and
                  nothing acknowledged on either side is lost
    follower-loss crash one follower: the majority keeps accepting writes
    quorum-loss   crash a majority: the survivor must not acknowledge a
                  write it cannot commit
    stale-read    a read on a follower issued after a write was acknowledged
                  must return that write
    half-close    a client that sends its commands and half-closes still
                  gets every reply
    deposed-read  freeze the leader until another is elected and writes,
                  then thaw it: its first served read is the new write
    forward-refused  pause three of five nodes: the remaining follower's
                  forwarded read is refused, never served, and its refusal
                  counter moves
    client-reset  a client resets with its read parked: the read's answer
                  is dropped once and the node lives on (run under asan)

kraft-loopy keeps its log in memory, so no scenario restarts a node: a
node restarted without its log and vote would be a different, unsafe
process under the same identity (docs/guides/embedding.md, section 9).
"""

from __future__ import annotations

import json
import socket
import struct
import time
from dataclasses import dataclass, field
from pathlib import Path
from typing import Callable

from kraft_validate import cluster
from kraft_validate.cluster import ClusterError, ClusterRecord, NodeRecord


@dataclass
class Ctx:
    root: Path
    name: str
    rec: ClusterRecord
    log: Callable[[str], None]
    checks: dict[str, bool] = field(default_factory=dict)
    steps: list[dict] = field(default_factory=list)
    killed: set[int] = field(default_factory=set)
    paused: set[int] = field(default_factory=set)

    # ------------------------------------------------------------ actions

    def send(self, node: NodeRecord, *commands: str,
             timeout: float = 3.0) -> list[dict]:
        try:
            replies = cluster.client_session(node.client_port, list(commands),
                                             timeout=timeout)
        except OSError as exc:
            replies = [{"type": "connect_failed", "value": str(exc),
                        "command": c} for c in commands]
        self.steps.append({"t": time.time(), "node": node.node_id,
                           "replies": replies})
        return replies

    def one(self, node: NodeRecord, command: str, timeout: float = 3.0) -> dict:
        return self.send(node, command, timeout=timeout)[0]

    def fault(self, node: NodeRecord, op: str) -> None:
        cluster.signal_node(self.root, self.name, node.node_id, op,
                            log=self.log)
        self.steps.append({"t": time.time(), "node": node.node_id,
                           "fault": op})
        if op == "kill":
            self.killed.add(node.node_id)
        elif op == "pause":
            self.paused.add(node.node_id)
        elif op == "resume":
            self.paused.discard(node.node_id)

    def check(self, name: str, ok: bool) -> bool:
        self.checks[name] = bool(ok)
        self.log(f"  {'ok  ' if ok else 'FAIL'} {name}")
        return ok

    # ------------------------------------------------------------ queries

    def reachable(self, exclude: set[int] = frozenset()) -> list[NodeRecord]:
        skip = self.killed | self.paused | set(exclude)
        return [n for n in self.rec.nodes if n.node_id not in skip]

    def wait_leader(self, exclude: set[int] = frozenset(),
                    timeout: float = 15.0) -> NodeRecord | None:
        """The node among the reachable ones that accepts a write, waiting
        up to ``timeout`` for an election to finish."""
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            for n in self.reachable(exclude):
                r = self.one(n, f"SET {cluster.PROBE_KEY} 1", timeout=2.0)
                if r["type"] == "ok":
                    return n
            time.sleep(0.25)
        return None

    def followers(self, leader: NodeRecord) -> list[NodeRecord]:
        return [n for n in self.reachable() if n.node_id != leader.node_id]


SCENARIOS: dict[str, tuple[int, Callable[[Ctx], None]]] = {}


def scenario(name: str, size: int = 3):
    """Register a scenario and the cluster size it defaults to."""
    def wrap(fn):
        SCENARIOS[name] = (size, fn)
        return fn
    return wrap


def _key(tag: str) -> str:
    return f"{tag}-{int(time.time() * 1000)}"


# ---------------------------------------------------------------- scenarios


@scenario("smoke")
def _smoke(c: Ctx) -> None:
    key, value = _key("smoke"), "v1"
    probes = {n.node_id: c.one(n, f"SET {key} {value}") for n in c.rec.nodes}
    leaders = [i for i, r in probes.items() if r["type"] == "ok"]
    redirects = {i: r["value"] for i, r in probes.items()
                 if r["type"] == "redirect"}
    c.check("exactly_one_node_accepted_the_write", len(leaders) == 1)
    c.check("followers_redirect_to_that_leader",
            bool(leaders) and len(redirects) == len(c.rec.nodes) - 1
            and all(v == leaders[0] for v in redirects.values()))
    if leaders:
        leader = next(n for n in c.rec.nodes if n.node_id == leaders[0])
        r = c.one(leader, f"GET {key}")
        c.check("leader_reads_back_the_write",
                r["type"] == "bulk" and r["value"] == value)
    else:
        c.check("leader_reads_back_the_write", False)


@scenario("client-api")
def _client_api(c: Ctx) -> None:
    leader = c.wait_leader()
    if not c.check("a_leader_is_elected", leader is not None):
        return
    k, n = _key("api"), _key("counter")
    r = c.send(leader, f"SET {k} bar", f"GET {k}", f"INCR {n}", f"INCR {n}",
               f"DEL {k}", f"GET {k}")
    c.check("set_acknowledges", r[0]["type"] == "ok")
    c.check("get_returns_the_value",
            r[1]["type"] == "bulk" and r[1]["value"] == "bar")
    c.check("incr_starts_at_one", r[2]["type"] == "int" and r[2]["value"] == 1)
    c.check("incr_increments", r[3]["type"] == "int" and r[3]["value"] == 2)
    c.check("del_acknowledges", r[4]["type"] in ("ok", "int"))
    c.check("get_after_del_is_nil", r[5]["type"] == "nil")


@scenario("admin")
def _admin(c: Ctx) -> None:
    leader = c.wait_leader()
    if not c.check("a_leader_is_elected", leader is not None):
        return
    status, info, snap = c.send(leader, "STATUS", "INFO", "SNAPSHOT")

    def fields(r):
        if r["type"] != "bulk":
            return {}
        return dict(line.split(":", 1) for line in r["value"].splitlines()
                    if ":" in line)

    s = fields(status)
    c.check("status_names_this_node", s.get("node_id") == str(leader.node_id))
    c.check("status_reports_leader_role",
            s.get("role") == "leader" and s.get("is_leader") == "1")
    c.check("info_names_this_node",
            fields(info).get("node_id") == str(leader.node_id))
    snap_fields = fields(snap)
    c.check("snapshot_reports_size_and_last_index",
            "size" in snap_fields and "last_index" in snap_fields)
    # Membership change and leadership transfer are not wired into the
    # example.  They must refuse, never report a change that did not happen.
    other = next(n for n in c.rec.nodes if n.node_id != leader.node_id)
    add, remove, transfer = c.send(
        leader, "ADD 59999 127.0.0.1:59999", f"REMOVE {other.node_id}",
        f"TRANSFER {other.node_id}")
    c.check("unimplemented_admin_commands_refuse",
            all(r["type"] == "error" for r in (add, remove, transfer)))


@scenario("failover")
def _failover(c: Ctx) -> None:
    old = c.wait_leader()
    if not c.check("a_leader_is_elected", old is not None):
        return
    k = _key("failover")
    c.check("write_before_crash_acknowledged",
            c.one(old, f"SET {k} before")["type"] == "ok")
    c.fault(old, "kill")
    new = c.wait_leader()
    if not c.check("a_new_leader_is_elected", new is not None):
        return
    c.check("new_leader_is_another_node", new.node_id != old.node_id)
    r = c.one(new, f"GET {k}")
    c.check("acknowledged_write_survives_the_crash",
            r["type"] == "bulk" and r["value"] == "before")
    c.check("new_leader_accepts_writes",
            c.one(new, f"SET {k}-after after")["type"] == "ok")


@scenario("pause-leader")
def _pause_leader(c: Ctx) -> None:
    old = c.wait_leader()
    if not c.check("a_leader_is_elected", old is not None):
        return
    a, b, z = _key("pause-a"), _key("pause-b"), _key("pause-z")
    c.check("write_before_pause_acknowledged",
            c.one(old, f"SET {a} 1")["type"] == "ok")
    c.fault(old, "pause")
    new = c.wait_leader()
    if not c.check("a_new_leader_is_elected_while_frozen", new is not None):
        c.fault(old, "resume")
        return
    c.check("write_on_new_leader_acknowledged",
            c.one(new, f"SET {b} 2")["type"] == "ok")
    c.fault(old, "resume")
    # The thawed leader still believes it leads until it hears the new
    # term.  Whatever it answers, it must not acknowledge a write that the
    # current leader does not hold.
    # Each attempt writes its own key, so every acknowledgement can be
    # checked against the current leader afterwards.
    acked: list[str] = []
    last = None
    deadline = time.monotonic() + 10.0
    attempt = 0
    while time.monotonic() < deadline:
        key = f"{z}-{attempt}"
        attempt += 1
        last = c.one(old, f"SET {key} stale", timeout=3.0)
        if last["type"] == "ok":
            acked.append(key)
        elif last["type"] == "redirect":
            break
        time.sleep(0.25)
    current = c.wait_leader(exclude={old.node_id}) or new
    lost = [k for k in acked
            if c.one(current, f"GET {k}").get("value") != "stale"]
    c.check("old_leader_acknowledges_nothing_the_new_leader_lacks", not lost)
    c.check("old_leader_steps_down",
            last is not None and last["type"] == "redirect")
    new = current
    ra, rb = c.send(new, f"GET {a}", f"GET {b}")
    c.check("writes_from_both_terms_survive",
            ra.get("value") == "1" and rb.get("value") == "2")


RETIREMENT_LINE = "READINDEX rounds retired on stint boundary"


def _read_unconfirmed(r: dict) -> bool:
    """The reply is kraft-loopy's READ_UNCONFIRMED refusal (nothing read)."""
    return (r.get("type") == "error"
            and str(r.get("value")).split()[:2] == ["ERR", "READ_UNCONFIRMED"])


def _log_size(node: NodeRecord) -> int:
    try:
        return Path(node.log).stat().st_size
    except OSError:
        return 0


def _log_since(node: NodeRecord, offset: int) -> str:
    try:
        with open(node.log, "rb") as fh:
            fh.seek(offset)
            return fh.read().decode(errors="replace")
    except OSError:
        return ""


def _first_served_read(c: Ctx, node: NodeRecord, key: str) -> dict | None:
    """At most two GETs of ``key`` on ``node``, the second only when the
    first is refused READ_UNCONFIRMED: the first reply that is not that
    refusal, or None when both were.  Each attempt waits for its reply
    (the socket timeout exceeds one read window), so no harness clock
    decides anything."""
    for _ in range(2):
        r = c.one(node, f"GET {key}")
        if not _read_unconfirmed(r):
            return r
    return None


@scenario("deposed-read")
def _deposed_read(c: Ctx) -> None:
    """A leader frozen until another is elected, then thawed: the first
    value it serves for a key must be the newer leader's write, never the
    one its own term left behind and never nil."""
    old = c.wait_leader()
    if not c.check("a_leader_is_elected", old is not None):
        return
    k, a, b = _key("deposed"), _key("deposed-a"), _key("deposed-b")
    c.check("write_before_pause_acknowledged",
            c.one(old, f"SET {a} 1")["type"] == "ok"
            and c.one(old, f"SET {k} old")["type"] == "ok")
    c.fault(old, "pause")
    new = c.wait_leader()
    if not c.check("a_new_leader_is_elected_while_frozen", new is not None):
        c.fault(old, "resume")
        return
    c.check("write_on_new_leader_acknowledged",
            c.one(new, f"SET {b} 2")["type"] == "ok"
            and c.one(new, f"SET {k} new")["type"] == "ok")
    offset = _log_size(old)
    c.fault(old, "resume")
    served = _first_served_read(c, old, k)
    stale = served is not None and (
        served["type"] == "nil"
        or (served["type"] == "bulk" and served["value"] == "old"))
    # Which arm the read took is reported, never asserted: a read the
    # thawed node took first retires its round inside Begin's own
    # check-quorum and prints kraft's retirement line; a later read finds
    # a follower and is forwarded.
    retired = RETIREMENT_LINE in _log_since(old, offset)
    c.steps.append({"deposed_read": served,
                    "retired_round_line_after_resume": retired})
    c.log(f"  deposed read served {served}; retirement line after resume: "
          f"{retired}")
    c.check("deposed_leader_serves_no_stale_value", not stale)
    c.check("deposed_leader_read_sees_the_new_write",
            served is not None and served["type"] == "bulk"
            and served["value"] == "new")
    current = c.wait_leader(exclude={old.node_id}) or new
    ra, rb = c.send(current, f"GET {a}", f"GET {b}")
    c.check("writes_from_both_terms_survive",
            ra.get("value") == "1" and rb.get("value") == "2")


def _status_fields(r: dict) -> dict[str, str]:
    """A STATUS reply's ``key:value`` lines as a dict ({} if not bulk)."""
    if r.get("type") != "bulk":
        return {}
    return dict(line.split(":", 1) for line in str(r["value"]).splitlines()
                if ":" in line)


def _counter(fields: dict[str, str], name: str) -> int | None:
    try:
        return int(fields[name])
    except (KeyError, ValueError):
        return None


def _quorumless_follower(c: Ctx) -> tuple[NodeRecord, dict] | None:
    """Five nodes: pause three followers, leaving the leader and one
    follower, two of five, so no read can be confirmed.  Returns the
    remaining follower and its STATUS fields read before the pauses, or
    None when the shape could not be built."""
    leader = c.wait_leader()
    if not c.check("a_leader_is_elected", leader is not None):
        return None
    followers = c.followers(leader)
    if not c.check("five_nodes_four_followers", len(followers) == 4):
        return None
    fourth = followers[3]
    before = _status_fields(c.one(fourth, "STATUS"))
    # The shape holds only while the remaining follower follows the leader
    # left running: had leadership moved to a node about to be paused, its
    # reads would be forwarded to a frozen node that answers nothing.
    c.steps.append({"shape": {"leader": leader.node_id,
                              "follower": fourth.node_id,
                              "follower_view": before}})
    if not c.check("the_remaining_follower_follows_the_running_leader",
                   before.get("leader_id") == str(leader.node_id)):
        return None
    for n in followers[:3]:
        c.fault(n, "pause")
    return fourth, before


@scenario("forward-refused", size=5)
def _forward_refused(c: Ctx) -> None:
    """A follower whose leader cannot confirm any read (three of five nodes
    paused) forwards a GET; every answer to the forward is a refusal, so
    the read is answered READ_UNCONFIRMED and never served, the follower
    counts the refusals it consumed, and it still answers STATUS."""
    shape = _quorumless_follower(c)
    if shape is None:
        return
    fourth, before = shape
    base = _counter(before, "read_forwards_refused")
    if not c.check("status_reports_read_forwards_refused", base is not None):
        return
    # The GET is sent at once after the pauses.
    k = _key("fwdrefused")
    replies = []
    for _ in range(2):
        r = c.one(fourth, f"GET {k}")
        replies.append(r)
        if _read_unconfirmed(r):
            break
    after = _counter(_status_fields(c.one(fourth, "STATUS")),
                     "read_forwards_refused")
    c.steps.append({"forward_refused": replies,
                    "read_forwards_refused": [base, after]})
    c.check("no_value_served_without_a_quorum",
            not any(r["type"] in ("bulk", "nil") for r in replies))
    c.check("forwarded_read_answers_read_unconfirmed",
            any(_read_unconfirmed(r) for r in replies))
    c.check("node_answers_status_after_the_read", after is not None)
    # Non-vacuity: the refusals were consumed, so the path ran.
    c.check("forward_refusals_consumed",
            after is not None and after - base >= 1)


@scenario("client-reset", size=5)
def _client_reset(c: Ctx) -> None:
    """A client resets its connection while its GET is parked: the read's
    answer finds the connection gone and is dropped exactly once, and the
    node lives on (the connection is freed once, after the read)."""
    shape = _quorumless_follower(c)
    if shape is None:
        return
    fourth, _ = shape
    k = _key("reset")
    baseline = None
    reset_sock = socket.create_connection(("127.0.0.1", fourth.client_port),
                                          timeout=3.0)
    try:
        reset_sock.sendall(f"GET {k}\r\n".encode())
        # Reset only once the read is seen parked, so the reset always finds
        # it in flight.  Each STATUS is sent when the previous reply came.
        try:
            with socket.create_connection(
                    ("127.0.0.1", fourth.client_port), timeout=3.0) as s:
                f = s.makefile("rb")
                for _ in range(10):
                    s.sendall(b"STATUS\r\n")
                    fields = _status_fields(cluster.read_reply(f))
                    if fields.get("reads_parked") == "1":
                        baseline = _counter(fields, "replies_dropped")
                        break
        except (ClusterError, OSError) as exc:
            c.steps.append({"client_reset": {"park_wait_failed": str(exc)}})
    finally:
        if baseline is not None:
            reset_sock.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER,
                                  struct.pack("ii", 1, 0))
        reset_sock.close()
    if not c.check("reset_found_the_read_parked", baseline is not None):
        return
    # A read parked after the reset has a later deadline on the same clock,
    # and each drive refuses every read past its deadline in one pass: when
    # this one is refused, the reset read's answer has been dropped.
    third = c.one(fourth, f"GET {k}")
    c.check("a_later_read_is_answered_read_unconfirmed",
            _read_unconfirmed(third))
    after = _counter(_status_fields(c.one(fourth, "STATUS")),
                     "replies_dropped")
    c.steps.append({"client_reset": {"replies_dropped": [baseline, after],
                                     "later_read": third}})
    c.check("node_answers_status_after_the_reset", after is not None)
    c.check("the_reset_reads_answer_is_dropped_once",
            after is not None and after - baseline == 1)


@scenario("stale-read")
def _stale_read(c: Ctx) -> None:
    """A read that starts after a write was acknowledged must see it.
    Writes on the leader, then at once reads the same key on a follower,
    many times; any read that returns the previous value is stale."""
    leader = c.wait_leader()
    if not c.check("a_leader_is_elected", leader is not None):
        return
    follower = c.followers(leader)[0]
    k = _key("stale")
    stale = 0
    rounds = 50
    for i in range(rounds):
        if c.one(leader, f"SET {k} v{i}")["type"] != "ok":
            continue
        r = c.one(follower, f"GET {k}")
        if r["type"] == "bulk" and r["value"] != f"v{i}":
            stale += 1
        elif r["type"] == "nil":
            stale += 1
    c.steps.append({"stale_follower_reads": stale, "rounds": rounds})
    c.log(f"  {stale}/{rounds} follower reads returned an older value")
    c.check("follower_reads_see_acknowledged_writes", stale == 0)
    # Distinguish stale from never: after a pause every node must hold the
    # last acknowledged value.
    time.sleep(2.0)
    final = {n.node_id: c.one(n, f"GET {k}").get("value")
             for n in c.reachable()}
    c.steps.append({"after_settle": final})
    c.log(f"  after settling: {final}")
    c.check("every_node_eventually_applies_the_writes",
            len(set(final.values())) == 1
            and next(iter(final.values())) == f"v{rounds - 1}")


def _half_closed_session(node: NodeRecord, payload: str,
                         labels: list[str]) -> list[dict]:
    """Send ``payload`` at once, half-close (shutdown of the write side, as
    `printf ... | nc` does), then read one reply per label."""
    replies: list[dict] = []
    try:
        with socket.create_connection(("127.0.0.1", node.client_port),
                                      timeout=3.0) as s:
            s.sendall(payload.encode())
            s.shutdown(socket.SHUT_WR)
            f = s.makefile("rb")
            for label in labels:
                try:
                    reply = cluster.read_reply(f)
                except (ClusterError, OSError) as exc:
                    reply = {"type": "closed", "value": str(exc)}
                reply["command"] = label
                replies.append(reply)
    except OSError as exc:
        replies = [{"type": "connect_failed", "value": str(exc)}]
    return replies


@scenario("half-close")
def _half_close(c: Ctx) -> None:
    """A client that sends its commands and then half-closes must still get
    every reply; a line the half-close cut short is answered INCOMPLETE and
    never executed."""
    leader = c.wait_leader()
    if not c.check("a_leader_is_elected", leader is not None):
        return
    k = _key("halfclose")
    commands = [f"SET {k} v", f"GET {k}"]
    replies = _half_closed_session(
        leader, "".join(f"{cmd}\r\n" for cmd in commands), commands)
    c.steps.append({"node": leader.node_id, "half_close": replies})
    c.check("every_command_answered_after_half_close",
            [r["type"] for r in replies] == ["ok", "bulk"])
    # The second connection's last line has no line ending: the input ended
    # inside it, so it is not a command.
    k2 = _key("halfclose-fragment")
    fragment = _half_closed_session(
        leader, f"SET {k2} v\r\nGET {k2}", [f"SET {k2} v", f"GET {k2}"])
    c.steps.append({"node": leader.node_id, "fragment": fragment})
    c.check("a_fragment_at_half_close_is_answered_incomplete",
            [r["type"] for r in fragment] == ["ok", "error"]
            and "INCOMPLETE" in str(fragment[-1].get("value")))


@scenario("follower-loss")
def _follower_loss(c: Ctx) -> None:
    leader = c.wait_leader()
    if not c.check("a_leader_is_elected", leader is not None):
        return
    victim = c.followers(leader)[0]
    c.fault(victim, "kill")
    k = _key("minority")
    c.check("majority_still_acknowledges_writes",
            c.one(leader, f"SET {k} ok", timeout=5.0)["type"] == "ok")
    r = c.one(leader, f"GET {k}")
    c.check("and_reads_them_back", r.get("value") == "ok")


@scenario("quorum-loss")
def _quorum_loss(c: Ctx) -> None:
    leader = c.wait_leader()
    if not c.check("a_leader_is_elected", leader is not None):
        return
    others = c.followers(leader)
    # Leave size // 2 nodes, one short of a majority (the leader among them).
    for n in others[: len(c.rec.nodes) - len(c.rec.nodes) // 2]:
        c.fault(n, "kill")
    # With a majority gone nothing can commit.  Ask the survivor (whatever
    # it now believes it is) to write; it must not say OK.
    k = _key("noquorum")
    time.sleep(1.0)
    r = c.one(leader, f"SET {k} must-not-ack", timeout=5.0)
    c.check("no_acknowledgement_without_a_quorum", r["type"] != "ok")


# ---------------------------------------------------------------- runner

# Lines a sanitizer prints when it finds a defect.  ASan aborts the node
# (seen as a death too); TSan and UBSan report and keep running, so only
# the log shows them.  LeakSanitizer reports at exit, so the scan runs after
# the cluster stops.
SANITIZER_MARKERS = ("ERROR: AddressSanitizer", "ERROR: LeakSanitizer",
                     "WARNING: ThreadSanitizer", "ERROR: ThreadSanitizer",
                     "ERROR: UndefinedBehaviorSanitizer", "runtime error:")


def sanitizer_reports(nodes: list[NodeRecord], context: int = 4
                      ) -> dict[int, list[str]]:
    """Each node's sanitizer reports: every marker line and the ``context``
    lines after it, capped at three reports per node.  Nodes with none are
    absent."""
    found: dict[int, list[str]] = {}
    for n in nodes:
        try:
            lines = Path(n.log).read_text(errors="replace").splitlines()
        except OSError:
            continue
        reports = [
            "\n".join(lines[i:i + 1 + context])
            for i, line in enumerate(lines)
            if any(m in line for m in SANITIZER_MARKERS)
        ][:3]
        if reports:
            found[n.node_id] = reports
    return found


def repeat(root: Path, name: str, binary: Path, which: str, *, times: int = 1,
           size: int | None = None, base_port: int | None = None,
           log=print) -> dict:
    """Run a scenario ``times`` times, each on a fresh cluster.  One run
    returns its own result; several return the last run's result with a
    ``runs`` summary: how many passed, and each failing run's failed checks
    and unplanned deaths.  Passes only if every run passed."""
    if times <= 1:
        return run(root, name, binary, which, size=size, base_port=base_port,
                   log=log)
    summaries = []
    last: dict = {}
    for i in range(times):
        log(f"scenario {which}: run {i + 1}/{times}")
        last = run(root, name, binary, which, size=size, base_port=base_port,
                   log=log)
        summaries.append({
            "run": i + 1, "ok": last["ok"],
            "failed": [k for k, ok in last["checks"].items() if not ok],
            "dead_nodes": {n: (w or {}).get("exit") or (w or {}).get("signal")
                           for n, w in last["dead_nodes"].items()},
        })
    passed = sum(s["ok"] for s in summaries)
    log(f"scenario {which}: {passed}/{times} runs passed")
    return {**last, "ok": passed == times,
            "runs": {"passed": passed, "total": times,
                     "failing": [s for s in summaries if not s["ok"]]}}


def run(root: Path, name: str, binary: Path, which: str, *,
        size: int | None = None, base_port: int | None = None,
        settle: float = 10.0, log=print) -> dict:
    if which not in SCENARIOS:
        raise ClusterError(f"unknown scenario {which!r}; "
                           f"known: {', '.join(SCENARIOS)}")
    default_size, fn = SCENARIOS[which]
    size = size or default_size
    rec = cluster.start(root, name, binary, size, base_port=base_port, log=log)
    c = Ctx(root=root, name=name, rec=rec, log=log)
    log(f"scenario {which} on {name} ({size} nodes)")
    try:
        # Every scenario begins from an elected cluster, except smoke,
        # which checks the election itself after a fixed settle.
        if which == "smoke":
            time.sleep(min(settle, 3.0))
        elif c.wait_leader(timeout=settle) is None:
            c.check("a_leader_is_elected", False)
        if not c.checks or all(c.checks.values()):
            fn(c)
    finally:
        for n in list(c.paused):
            cluster.signal_node(root, name, n, "resume", log=log)
        dead = {}
        for n in rec.nodes:
            if n.node_id not in c.killed and cluster.node_state(n) != "alive":
                dead[n.node_id] = cluster.explain_death(n)
        c.check("no_unplanned_node_death", not dead)
        result = {"scenario": which, "cluster": name, "size": size,
                  "checks": c.checks, "ok": bool(c.checks)
                  and all(c.checks.values()),
                  "killed": sorted(c.killed), "dead_nodes": dead,
                  "steps": c.steps}
        cluster.stop(root, name, log=log, expected_dead=c.killed)
        reports = sanitizer_reports(rec.nodes)
        c.check("no_sanitizer_report", not reports)
        result["sanitizer_reports"] = reports
        result["ok"] = all(c.checks.values())
        out = root / name / f"scenario-{which}.json"
        out.write_text(json.dumps(result, indent=2) + "\n")
    return result
