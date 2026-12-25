#!/usr/bin/env python3
"""Comms' lab (tools/lab/README.md): calls on real sockets, NATs and time, and between versions. Runs inside the labs'
privileged container on pp-cpp-amp's lab machinery (netlab.py, labnode.py — run.sh mounts them); exits non-zero when a
scenario fails.

Each scenario builds a network shape, starts devices (pp-comms-lab-node: the call stack with no GUI) and a serving node
(the same binary with --serve: their seed and their group calls' relay), and asserts on what the calls show (`state`)
and the frames the engines count. A scenario in VERSIONS runs again with one device from an older build (--old-node),
each way round (CL004)."""

import argparse
import json
import os
import shutil
import signal
import sys
import threading
import time
import traceback

from labnode import LabNode
from netlab import PORT, Scenario, sh

# The engine sends an audio frame every 40 ms (silence included, V067): 25 a second.
FRAMES_PER_SECOND = 25
# The longest wait between two received frames on a steady call (the network's jitter and the receive path's).
STEADY_MAX_GAP_MS = 400
# A call that moves from a relayed link to a direct one: how long until it does, the longest wait between two frames
# meanwhile, and the frames under way or between two reads of the counts.
MOVE_S = 60
MOVE_MAX_GAP_MS = 250
MOVE_SLACK_FRAMES = 5
# The hearing check's tones (media/HearingMeter.h kHearingToneHz): a current device sends the one at its place in
# `devices`, and says whose it hears (audio-resilience B1).
TONES_HZ = [440, 560, 680, 800, 920, 1040, 1160, 1280]
# I1's budget once a disruption is over (audio-resilience DESIGN § Invariants), and I2's.
RECOVER_S = 3
HONEST_S = 2


class CommsNode(LabNode):
    """pp-comms-lab-node's commands (CommsLabNode.cpp)."""

    def __init__(self, *args, **kwargs):
        super().__init__(*args, **kwargs)
        self.account = self.ready.get("account", "")
        self.tone = None  # the tone its mic sends (--tone), None for a node without devices (an older build)
        self.suspended = False

    # The OS's events on the device's emulated phone (--phone; audio-resilience B5, CommsLabAudio.cpp).

    def os_event(self, cmd, *args):
        return self.command(cmd, 15, cmd=cmd, args=list(args))

    def audio_state(self):
        return self.command("audio_state", 15, cmd="audio_state")

    def suspend(self):
        """The OS suspends the app: SIGSTOP of the node's process (`ip netns exec` execs it: the pid is the node's).
        It runs nothing until resumed; its sockets age."""
        os.kill(self.proc.pid, signal.SIGSTOP)
        self.suspended = True

    def resume(self):
        os.kill(self.proc.pid, signal.SIGCONT)
        self.suspended = False

    def contact(self, other, ip):
        return self.command("contact", 15, cmd="contact", account=other.account, peer=other.peer_id,
                            multiaddr=Scenario.addr(other, ip))

    def group(self, group_id, members, epoch=None):
        """The group's chat; `epoch`: this device's copy of its list (newer the higher; an older node ignores it)."""
        fields = {"group_id": group_id, "members": [m.account for m in members]}
        if epoch is not None:
            fields["epoch"] = epoch
        return self.command("group", 15, cmd="group", **fields)

    def call(self, *people, group_id=None):
        fields = {"cmd": "call", "to": [p.account for p in people]}
        if group_id:
            fields["group_id"] = group_id
        return self.command("call", 20, **fields)

    def send(self, **fields):
        """A command without waiting for its answer (wait for it with `wait`)."""
        self.proc.stdin.write(json.dumps(fields) + "\n")
        self.proc.stdin.flush()

    def accept(self):
        return self.command("accept", 15, cmd="accept")

    def decline(self):
        return self.command("decline", 15, cmd="decline")

    def leave(self):
        return self.command("leave", 15, cmd="leave")

    def watch(self):
        return self.command("watch", 15, cmd="watch")

    def network(self):
        return self.command("network", 15, cmd="network")

    def state(self):
        return self.command("state", 20, cmd="state")

    # --- The live mode (--live: a product without calls, live-products LP002) ---

    def live(self, session, relay, members, timeout=30, note=""):
        """The session on `relay` (a seed's address), the other `members` admitted with their keys (none: this device
        asks to join, with `note`); once seated."""
        return self.command("live", timeout, cmd="live", session=session, relay=relay, note=note,
                            members=[{"id": m.account, "identity_key": m.ready.get("identity_key", "")}
                                     for m in members])

    def admit(self, who):
        return self.command("admit", 15, cmd="admit", id=who.account)

    def refuse(self, who, reason):
        return self.command("refuse", 15, cmd="refuse", id=who.account, reason=reason)

    def send_text(self, text):
        return self.command("send", 15, cmd="send", text=text)

    def signal(self, kind, *to):
        return self.command("signal", 15, cmd="signal", kind=kind, to=[m.account for m in to])

    def forge(self):
        return self.command("forge", 15, cmd="forge")

    def replay(self):
        return self.command("replay", 15, cmd="replay")

    def kill(self):
        """The device dies: no leave, no bye."""
        self.proc.kill()
        self.proc.wait()
        try:
            self.proc.stdin.close()
        except (BrokenPipeError, OSError):
            pass

    def quit(self, timeout=20):
        if self.proc.poll() is not None:  # killed by the scenario
            return self.proc.returncode
        if self.suspended:
            self.resume()
        return super().quit(timeout)


# --- Waiting on what the calls show ---------------------------------------------------------------------------------


def until(nodes, ok, timeout, step=0.25):
    """Poll each node's state until `ok(states)` holds (states: name → state) or `timeout`; the last states."""
    end = time.monotonic() + timeout
    while True:
        states = {node.name: node.state() for node in nodes}
        if ok(states) or time.monotonic() > end:
            return states
        time.sleep(step)


def in_call(state):
    return state.get("phase") == "InCall" and state.get("media_status") == "Live"


def watch(state):
    return state.get("media", {}).get("watch", {})


def call_row(state, call_id):
    for row in state.get("calls", []):
        if row.get("call_id") == call_id:
            return row
    return {}


def publishers(state):
    """Publisher streams the engine has received from (since its start)."""
    return [x for x in state.get("media", {}).get("streams", []) if x.get("rx", 0) > 0]


def stream_rx(state):
    """Frames received per publisher stream since the watch."""
    return {s["stream"]: s["rx"] for s in watch(state).get("streams", [])}


def expect_media(s, name, state, seconds, publishers=1, max_gap_ms=STEADY_MAX_GAP_MS):
    """`name` received from `publishers` streams for the last `seconds` (most frames, no long gap)."""
    w = watch(state)
    least = int(seconds * FRAMES_PER_SECOND * 0.8) * publishers
    s.expect(f"{name}: frames arrive", w.get("rx", 0) >= least, w)
    heard = [rx for rx in stream_rx(state).values() if rx >= seconds * FRAMES_PER_SECOND * 0.6]
    s.expect(f"{name}: from {publishers} publisher(s)", len(heard) >= publishers, w)
    s.expect(f"{name}: no gap past {max_gap_ms} ms", 0 < w.get("max_gap_ms", -1) <= max_gap_ms, w)
    s.expect(f"{name}: frames go out", w.get("tx", 0) >= int(seconds * FRAMES_PER_SECOND * 0.8), w)


# --- Shapes -----------------------------------------------------------------------------------------------------------


def devices(s, names, seeds, phone=None, rules=None):
    """Start a device in each namespace of `names`, its seeds `seeds`, all on this scenario's inbox. A current device
    sends the tone at its place (--tone) and says whose it hears; `phone` ("ios", "android") gives each current device
    an emulated phone (--phone), under `rules` (the iPhone's variants, --rules). An older build takes none of these."""
    inbox = os.path.join(s.out, f"{s.name}-inbox")
    shutil.rmtree(inbox, ignore_errors=True)
    os.makedirs(inbox)
    args = ["--inbox", inbox]
    for seed in seeds:
        args += ["--seed", seed]
    nodes = []
    for i, name in enumerate(names):
        audio = []
        if s.versions.get(name) != "old":
            audio = ["--tone", str(i % len(TONES_HZ))]
            if phone:
                audio += ["--phone", phone]
            if rules:
                audio += ["--rules", rules]
        node = s.node(name, name, *args, *audio)
        node.tone = TONES_HZ[i % len(TONES_HZ)] if audio else None
        nodes.append(node)
    return nodes


def live_devices(s, names, seeds):
    """Start the live product (--live) in each namespace of `names`, its seeds `seeds`."""
    args = ["--live"]
    for seed in seeds:
        args += ["--seed", seed]
    return [s.node(name, name, *args) for name in names]


def live_session(s, nodes, relay, session="game:table-1"):
    """Each of `nodes` starts the session on `relay`, the others admitted with their keys (as a link names them)."""
    for node in nodes:
        r = node.live(session, relay, [m for m in nodes if m is not node])
        s.expect(f"{node.name}: seated", r.get("ok"), r)


def got(state, field, sender, what):
    """How many of `state`'s signals (kind) or data (text) came from `sender` and read `what`."""
    key = "kind" if field == "signals" else "text"
    return len([x for x in state.get(field, []) if x.get("from") == sender.account and x.get(key) == what])


def asked(state, sender):
    """The notes `sender` asked to be admitted with, in `state`."""
    return [x.get("note") for x in state.get("asked", []) if x.get("from") == sender.account]


def introduce(pairs):
    """Each device knows the other: (node, ip it advertises) for each."""
    for one, one_ip in pairs:
        for other, other_ip in pairs:
            if one is not other:
                r = one.contact(other, other_ip)
                if not r.get("ok"):
                    raise RuntimeError(f"{one.name} contact {other.name}: {r}")


def lan(s, hosts, relays=1):
    """`hosts` on one LAN behind a cone router; `relays` serving nodes outside (11.0.0.10, .20, …). The relays' seeds."""
    n = s.net
    n.bridge("inet0")
    n.bridge("lan1")
    seeds = []
    for i in range(relays):
        name = f"relay{i + 1}"
        ip = f"11.0.0.{10 * (i + 1)}"
        n.host(name, "inet0", f"{ip}/24")
        relay = s.node(name, name, "--serve")
        seeds.append(s.addr(relay, ip))
    n.router("r1", "inet0", "11.0.0.2/24", "lan1", "10.1.0.1/24", "cone")
    ips = {}
    for i, host in enumerate(hosts):
        ips[host] = f"10.1.0.{i + 2}"
        n.host(host, "lan1", f"{ips[host]}/24", "10.1.0.1")
    return seeds, ips


def behind_nats(s, hosts, nat, routed=False, relays=1):
    """Each of `hosts` behind its own NAT router (`nat`: cone or symmetric); relays outside. Flat internet on inet0, or
    `routed` (two core routers between two edges, 20 ms per access link)."""
    n = s.net
    seeds = []
    if routed:
        n.routed_internet()
        for i in range(relays):
            name = f"relay{i + 1}"
            ip = f"11.0.0.{10 * (i + 1)}"
            n.host(name, "mid", f"{ip}/24")
            n.service_routes(name)
            seeds.append(s.addr(s.node(name, name, "--serve"), ip))
    else:
        n.bridge("inet0")
        for i in range(relays):
            name = f"relay{i + 1}"
            ip = f"11.0.0.{10 * (i + 1)}"
            n.host(name, "inet0", f"{ip}/24")
            seeds.append(s.addr(s.node(name, name, "--serve"), ip))
    ips = {}
    for i, host in enumerate(hosts):
        lan_bridge = f"lan{i + 1}"
        router = f"r{i + 1}"
        n.bridge(lan_bridge)
        if routed:
            edge = ("edgea", "11.0.1") if i % 2 == 0 else ("edgeb", "11.0.2")
            n.router(router, edge[0], f"{edge[1]}.{i + 2}/24", lan_bridge, f"10.{i + 1}.0.1/24", nat,
                     wan_gateway=f"{edge[1]}.1")
            n.netem(router, "wan", "delay 20ms")
        else:
            n.router(router, "inet0", f"11.0.0.{100 + i}/24", lan_bridge, f"10.{i + 1}.0.1/24", nat)
        ips[host] = f"10.{i + 1}.0.2"
        n.host(host, lan_bridge, f"{ips[host]}/24", f"10.{i + 1}.0.1")
    return seeds, ips


def cut(ns):
    """`ns` loses its network: every UDP datagram in and out dropped (undo: mend)."""
    sh(f"ip netns exec {ns} nft add table inet labcut")
    sh(f"ip netns exec {ns} nft 'add chain inet labcut in {{ type filter hook input priority 0; }}'")
    sh(f"ip netns exec {ns} nft 'add chain inet labcut out {{ type filter hook output priority 0; }}'")
    sh(f"ip netns exec {ns} nft add rule inet labcut in meta l4proto udp drop")
    sh(f"ip netns exec {ns} nft add rule inet labcut out meta l4proto udp drop")


def mend(ns):
    sh(f"ip netns exec {ns} nft delete table inet labcut")


def drop_udp_from(ns, ip):
    """In `ns`, drop every UDP datagram from `ip` (undo: allow_udp)."""
    sh(f"ip netns exec {ns} nft add table inet labdrop")
    sh(f"ip netns exec {ns} nft 'add chain inet labdrop in {{ type filter hook input priority 0; }}'")
    sh(f"ip netns exec {ns} nft add rule inet labdrop in ip saddr {ip} meta l4proto udp drop")


def allow_udp(ns):
    sh(f"ip netns exec {ns} nft delete table inet labdrop")


def place_and_answer(s, caller, callee, timeout=45):
    """`caller` calls `callee`, who answers once it rings; both in the call with media live. The call id."""
    placed = caller.call(callee)
    s.expect("the call is placed", placed.get("ok"), placed)
    rang = until([callee], lambda st: st[callee.name].get("ringing"), 20)
    s.expect(f"{callee.name} rings", rang[callee.name].get("ringing") == placed.get("call_id"), rang[callee.name])
    callee.accept()
    states = until([caller, callee], lambda st: all(in_call(x) for x in st.values()), timeout)
    for name, state in states.items():
        s.expect(f"{name}: in the call, media live", in_call(state), state)
    return placed.get("call_id"), states


def heard_tones(state):
    """The tones this device's hearing check hears now, one per stream (an older build says none)."""
    return {x["heard"]["tone"] for x in state.get("media", {}).get("streams", []) if x.get("heard", {}).get("tone")}


def hears(node, others, state):
    """`node`, by its `state`, hears the tone of each of `others` that sends one (True when it has no hearing check)."""
    if node.tone is None:
        return True
    want = {o.tone for o in others if o.tone is not None}
    return want <= heard_tones(state)


def expect_heard(s, nodes, within=0):
    """The hearing check (B1): each current device hears the tone of every other current one (within `within` s). The
    counters alone pass a call nobody hears (V067: silence is sent too), so this is checked beside them."""
    end = time.monotonic() + within
    for node in nodes:
        others = [o for o in nodes if o is not node]
        state = node.state()  # one answer decides, and is the one reported: the next may say another thing
        while not hears(node, others, state) and time.monotonic() < end:
            time.sleep(0.25)
            state = node.state()
        s.expect(f"{node.name}: hears the others", hears(node, others, state),
                 {"heard": sorted(heard_tones(state)), "media": state.get("media", {})})


def steady(s, nodes, seconds=5, publishers=1):
    """Media flows steadily at each of `nodes` for `seconds`, and each hears the others."""
    for node in nodes:
        node.watch()
    time.sleep(seconds)
    for node in nodes:
        expect_media(s, node.name, node.state(), seconds, publishers)
    expect_heard(s, nodes)


def hang_up(s, leaver, other, call_id):
    leaver.leave()
    states = until([leaver, other], lambda st: all(x.get("phase") == "Idle" for x in st.values()), 20)
    for name, state in states.items():
        s.expect(f"{name}: idle after the hang-up", state.get("phase") == "Idle", state)
    s.expect(f"{leaver.name} left", call_row(states[leaver.name], call_id).get("end_reason") == "LocalLeave",
             states[leaver.name])
    s.expect(f"{other.name}: ended by them", call_row(states[other.name], call_id).get("end_reason") == "RemoteEnded",
             states[other.name])


# --- Scenarios --------------------------------------------------------------------------------------------------------


def lan_call(s):
    """C1 — two devices on one LAN behind a router; a serving node outside. A 1:1 call placed and answered: both in
    the call, media both ways with no gap, the hang-up ends it on both sides."""
    seeds, ips = lan(s, ["a", "b"])
    a, b = devices(s, ["a", "b"], seeds)
    introduce([(a, ips["a"]), (b, ips["b"])])
    call_id, states = place_and_answer(s, a, b)
    s.results["path_kind"] = {n: st.get("path_kind") for n, st in states.items()}
    steady(s, [a, b])
    hang_up(s, a, b, call_id)


def relayed_call(s):
    """C2 — each device behind its own symmetric NAT (no punch can work); a serving node outside. The call connects
    over the relay and media flows both ways."""
    seeds, ips = behind_nats(s, ["a", "b"], "symmetric")
    a, b = devices(s, ["a", "b"], seeds)
    introduce([(a, ips["a"]), (b, ips["b"])])
    call_id, states = place_and_answer(s, a, b, timeout=60)
    s.results["path_kind"] = {n: st.get("path_kind") for n, st in states.items()}
    steady(s, [a, b])
    hang_up(s, b, a, call_id)


def punched_call(s):
    """C3 — each device behind its own cone NAT, two core routers between, 20 ms per access link; a serving node in
    the middle. The call connects (relayed or punched) and media flows; within 20 s it is on a direct link (the
    upgrade punches through the cone NATs), with no gap past 1 s while it moves."""
    seeds, ips = behind_nats(s, ["a", "b"], "cone", routed=True)
    a, b = devices(s, ["a", "b"], seeds)
    introduce([(a, ips["a"]), (b, ips["b"])])
    call_id, states = place_and_answer(s, a, b, timeout=60)
    s.results["first_path_kind"] = {n: st.get("path_kind") for n, st in states.items()}
    for node in (a, b):
        node.watch()
    direct = ("direct", "punched")
    moved = until([a, b], lambda st: all(x.get("path_kind") in direct for x in st.values()), 20, step=0.5)
    s.results["path_kind"] = {n: st.get("path_kind") for n, st in moved.items()}
    s.expect("the call moves onto a direct link", all(x.get("path_kind") in direct for x in moved.values()),
             s.results["path_kind"])
    time.sleep(3)
    for node in (a, b):
        st = node.state()
        s.expect(f"{node.name}: in the call", in_call(st), st)
        s.expect(f"{node.name}: no gap past 1000 ms over the move", 0 < watch(st).get("max_gap_ms", -1) <= 1000,
                 watch(st))
    hang_up(s, a, b, call_id)


def relayed_call_goes_direct(s):
    """C21 — C3's shape, each device dropping what comes from the other's NAT, so the call can only start relayed. With
    media flowing the drops go, and the call moves onto a direct link make-before-break: the old path carries media
    until the new one does. Expect both on a direct link, no gap past MOVE_MAX_GAP_MS over the move, and as many frames
    received as the other sent (within MOVE_SLACK_FRAMES, what is under way when the counts are read)."""
    seeds, ips = behind_nats(s, ["a", "b"], "cone", routed=True)
    drop_udp_from("a", "11.0.2.3")  # b's NAT
    drop_udp_from("b", "11.0.1.2")  # a's
    a, b = devices(s, ["a", "b"], seeds)
    introduce([(a, ips["a"]), (b, ips["b"])])
    call_id, _ = place_and_answer(s, a, b, timeout=60)
    steady(s, [a, b], seconds=10)  # long enough for the upgrade's punches, which must fail
    first = {n.name: n.state().get("path_kind") for n in (a, b)}
    s.expect("the call stays relayed while they are dropped", set(first.values()) == {"circuit"}, first)
    for node in (a, b):
        node.watch()
    allow_udp("a")
    allow_udp("b")
    opened = time.monotonic()
    direct = ("direct", "punched")
    moved = until([a, b], lambda st: all(x.get("path_kind") in direct for x in st.values()), MOVE_S, step=0.5)
    s.results["moved_after_s"] = round(time.monotonic() - opened, 1)
    s.results["path_kind"] = {n: st.get("path_kind") for n, st in moved.items()}
    s.expect("the call moves onto a direct link", all(x.get("path_kind") in direct for x in moved.values()),
             s.results["path_kind"])
    time.sleep(3)  # media on the new path a while
    end = {n.name: n.state() for n in (a, b)}
    for name, other in (("a", "b"), ("b", "a")):
        got, sent = watch(end[name]), watch(end[other])
        s.results[f"{name}_over_the_move"] = {"rx": got.get("rx"), "sent": sent.get("tx"),
                                              "max_gap_ms": got.get("max_gap_ms")}
        s.expect(f"{name}: in the call", in_call(end[name]), end[name])
        s.expect(f"{name}: no gap past {MOVE_MAX_GAP_MS} ms over the move",
                 0 < got.get("max_gap_ms", -1) <= MOVE_MAX_GAP_MS, got)
        s.expect(f"{name}: no frame lost to the move", got.get("rx", 0) >= sent.get("tx", 0) - MOVE_SLACK_FRAMES,
                 {"got": got, "sent": sent})
    expect_heard(s, [a, b])
    hang_up(s, a, b, call_id)


def link_lost_and_mended(s):
    """C4 — a 1:1 call on a LAN; one device loses its network for 8 s. Both show the call reconnecting (the path
    Recovering: the link lost; the peer is not dimmed meanwhile, our side's recovery says so), then the link comes back:
    the call goes on, media flows again, nothing ended."""
    seeds, ips = lan(s, ["a", "b"])
    a, b = devices(s, ["a", "b"], seeds)
    introduce([(a, ips["a"]), (b, ips["b"])])
    call_id, _ = place_and_answer(s, a, b)
    steady(s, [a, b], seconds=3)
    cut("a")
    lost = until([a, b], lambda st: all(x.get("media_status") == "Reconnecting" for x in st.values()), 12)
    for name, state in lost.items():
        s.expect(f"{name}: reconnecting while the link is gone", state.get("media_status") == "Reconnecting", state)
    time.sleep(max(0, 8 - 4))
    mend("a")
    back = until([a, b], lambda st: all(in_call(x) for x in st.values()), 30)
    for name, state in back.items():
        s.expect(f"{name}: back in the call", in_call(state), state)
        s.expect(f"{name}: the call did not end", call_row(state, call_id).get("state") == "Joined", state)
    steady(s, [a, b], seconds=4)
    hang_up(s, b, a, call_id)


def link_lost_for_good(s):
    """C5 — a 1:1 call on a LAN; one device loses its network for good. Past the reconnect window (30 s) the call
    ends on the side still online, as dropped, and on the cut-off side too."""
    seeds, ips = lan(s, ["a", "b"])
    a, b = devices(s, ["a", "b"], seeds)
    introduce([(a, ips["a"]), (b, ips["b"])])
    call_id, _ = place_and_answer(s, a, b)
    cut("a")
    ended = until([a, b], lambda st: all(call_row(x, call_id).get("state") == "Ended" for x in st.values()), 60,
                  step=1.0)
    for name, state in ended.items():
        s.expect(f"{name}: the call ended", call_row(state, call_id).get("state") == "Ended", state)
    s.results["end_reasons"] = {n: call_row(st, call_id).get("end_reason") for n, st in ended.items()}
    mend("a")


def calling_each_other(s):
    """C6 — both press Call before either invite lands. Each keeps the lower call id: one call, no ring, both in."""
    seeds, ips = lan(s, ["a", "b"])
    a, b = devices(s, ["a", "b"], seeds)
    introduce([(a, ips["a"]), (b, ips["b"])])
    a.send(cmd="call", to=[b.account])
    b.send(cmd="call", to=[a.account])
    placed = [a.wait("call", 20), b.wait("call", 20)]
    s.expect("both calls are placed", all(p.get("ok") for p in placed), placed)
    winner = min(p.get("call_id", "") for p in placed)
    states = until([a, b], lambda st: all(in_call(x) for x in st.values()), 45)
    for name, state in states.items():
        s.expect(f"{name}: in the call", in_call(state), state)
        s.expect(f"{name}: the one call is the lower id", state.get("active_call_id") == winner, state)
        s.expect(f"{name}: nothing rings", not state.get("ringing"), state)
    steady(s, [a, b], seconds=3)
    hang_up(s, a, b, winner)


def two_then_three(s):
    """C7 — a group call of three on a LAN, a serving node outside. The first answer makes a 1:1 call (the pair); the
    third's answer moves the call onto the relay (V050), the pair's media closing at the seat's commit (S5e step 7).
    Expect each in the call on the relay, hearing the two others, and the two who were on the pair heard through the
    move with no gap past 2 s."""
    seeds, ips = lan(s, ["a", "b", "c"])
    a, b, c = devices(s, ["a", "b", "c"], seeds)
    introduce([(a, ips["a"]), (b, ips["b"]), (c, ips["c"])])
    for node in (a, b, c):
        node.group("g1", [a, b, c])
    placed = a.call(b, c, group_id="g1")
    s.expect("the group call is placed", placed.get("ok"), placed)
    call_id = placed.get("call_id")
    until([b, c], lambda st: all(x.get("ringing") for x in st.values()), 20)
    b.accept()
    pair = until([a, b], lambda st: all(in_call(x) for x in st.values()), 45)
    for name, state in pair.items():
        s.expect(f"{name}: in the call (two joined)", in_call(state), state)
    s.results["pair_path"] = {n: st.get("media_path") for n, st in pair.items()}
    for node in (a, b):
        node.watch()
    c.accept()
    three = until([a, b, c], lambda st: all(in_call(x) and x.get("media_path") == "hop" and len(publishers(x)) >= 2
                                            for x in st.values()), 60)
    for name, state in three.items():
        s.expect(f"{name}: in the call on the relay", in_call(state) and state.get("media_path") == "hop", state)
    time.sleep(3)
    for node in (a, b):
        st = node.state()
        s.expect(f"{node.name}: no gap past 2000 ms over the move", 0 < watch(st).get("max_gap_ms", -1) <= 2000,
                 watch(st))
    steady(s, [a, b, c], seconds=5, publishers=2)
    for node in (a, b, c):
        node.leave()
    ended = until([a, b, c], lambda st: all(x.get("phase") == "Idle" for x in st.values()), 20)
    for name, state in ended.items():
        s.expect(f"{name}: idle after leaving", state.get("phase") == "Idle", state)
    s.results["call_id"] = call_id


def owner_dies_with_relay(s):
    """C8 — a group call of three on a relay; the call's owner (the earliest joined: the caller) and that relay die at
    once. The two left lose their seat; past the gone window each probes the owner and the other (S5e 6d), finds the
    owner gone and the other there, and the hand-over moves the group to the other relay. Expect the two in the call
    again, hearing each other."""
    seeds, ips = lan(s, ["a", "b", "c"], relays=2)
    a, b, c = devices(s, ["a", "b", "c"], seeds)
    introduce([(a, ips["a"]), (b, ips["b"]), (c, ips["c"])])
    for node in (a, b, c):
        node.group("g1", [a, b, c])
    placed = a.call(b, c, group_id="g1")
    until([b, c], lambda st: all(x.get("ringing") for x in st.values()), 20)
    b.accept()
    until([a, b], lambda st: all(in_call(x) for x in st.values()), 45)
    c.accept()
    three = until([a, b, c], lambda st: all(in_call(x) and x.get("media_path") == "hop" and len(publishers(x)) >= 2
                                            for x in st.values()), 60)
    s.expect("three on the relay", all(in_call(x) and x.get("media_path") == "hop" for x in three.values()), three)
    if not all(in_call(x) for x in three.values()):
        return
    relays = [n for n in s.nodes if n.name.startswith("relay")]
    # The owner and the group's relay die together. Which relay the group took is the owner's pick: kill the one whose
    # media relay seats the three.
    on = [r for r in relays if r.command("snapshot", 10, cmd="snapshot").get("relay_participants", 0) >= 3]
    s.results["group_relay"] = [r.name for r in on]
    died = time.monotonic()
    a.kill()
    for relay in on[:1] or relays[:1]:
        relay.kill()
    for node in (b, c):
        node.watch()
    again = until([b, c], lambda st: all(in_call(x) and len([v for v in stream_rx(x).values() if v > 25]) >= 1
                                         for x in st.values()), 120, step=1.0)
    s.results["recovered_after_s"] = round(time.monotonic() - died, 1)
    for name, state in again.items():
        s.expect(f"{name}: in the call again, hearing the other", in_call(state) and
                 len([v for v in stream_rx(state).values() if v > 25]) >= 1, state)
    s.results["call_id"] = placed.get("call_id")


def last_one_stays(s):
    """C9 — a group call of three on the relay; two leave. The last one stays in the call, waiting for the others
    (V053: "Waiting for others…", 2 min); one of those who left joins again while it lasts, from the group's call
    button (a join request answered with the mid-call invite). Expect the two in the call again, hearing each other."""
    seeds, ips = lan(s, ["a", "b", "c"])
    a, b, c = devices(s, ["a", "b", "c"], seeds)
    introduce([(a, ips["a"]), (b, ips["b"]), (c, ips["c"])])
    for node in (a, b, c):
        node.group("g1", [a, b, c])
    placed = a.call(b, c, group_id="g1")
    call_id = placed.get("call_id")
    until([b, c], lambda st: all(x.get("ringing") for x in st.values()), 20)
    b.accept()
    until([a, b], lambda st: all(in_call(x) for x in st.values()), 45)
    c.accept()
    three = until([a, b, c], lambda st: all(in_call(x) and len(publishers(x)) >= 2 for x in st.values()), 60)
    s.expect("three in the call", all(in_call(x) for x in three.values()), three)
    a.leave()
    b.leave()
    alone = until([c], lambda st: st["c"].get("alone_until_ms", 0) > 0, 30)["c"]
    s.expect("c: still in the call, waiting for the others", alone.get("phase") == "InCall" and
             alone.get("alone_until_ms", 0) > 0 and call_row(alone, call_id).get("state") == "Joined", alone)
    rejoined = b.call(a, c, group_id="g1")  # the group's call button: the call is joinable, so it joins it
    s.expect("b joins the call again", rejoined.get("ok"), rejoined)
    back = until([b, c], lambda st: all(in_call(x) and x.get("active_call_id") == call_id for x in st.values()), 45)
    for name, state in back.items():
        s.expect(f"{name}: in the same call", in_call(state) and state.get("active_call_id") == call_id, state)
    s.expect("c: no longer alone", back["c"].get("alone_until_ms", 0) == 0, back["c"])
    steady(s, [b, c], seconds=4)
    for node in (b, c):
        node.leave()
    ended = until([b, c], lambda st: all(x.get("phase") == "Idle" for x in st.values()), 20)
    for name, state in ended.items():
        s.expect(f"{name}: idle after leaving", state.get("phase") == "Idle", state)


def two_answer_at_once(s):
    """C10 — a group call of three; both invitees answer at the same moment. The owner may count two at the first
    answer and start the pair with that one, then three at the second and take the relay, closing the pair it was
    connecting (LS009 change 7) while the first still counts two. That one waits for the group's relay and takes the
    one the owner named (change 1, amended 2026-12-11; a consumer's lab saw it end the call about 1 run in 17). Expect
    all three in the call on the relay, each hearing the two others."""
    seeds, ips = lan(s, ["a", "b", "c"])
    a, b, c = devices(s, ["a", "b", "c"], seeds)
    introduce([(a, ips["a"]), (b, ips["b"]), (c, ips["c"])])
    for node in (a, b, c):
        node.group("g1", [a, b, c])
    placed = a.call(b, c, group_id="g1")
    call_id = placed.get("call_id")
    until([b, c], lambda st: all(x.get("ringing") for x in st.values()), 20)
    b.send(cmd="accept")
    c.send(cmd="accept")
    s.expect("both answer", b.wait("accept", 15).get("ok") and c.wait("accept", 15).get("ok"), "")
    three = until([a, b, c], lambda st: all(in_call(x) and x.get("media_path") == "hop" and len(publishers(x)) >= 2
                                            for x in st.values()), 75)
    for name, state in three.items():
        s.expect(f"{name}: in the call on the relay", in_call(state) and state.get("media_path") == "hop", state)
        s.expect(f"{name}: the call did not end", call_row(state, call_id).get("state") == "Joined", state)
    steady(s, [a, b, c], seconds=4, publishers=2)
    for node in (a, b, c):
        node.leave()
    until([a, b, c], lambda st: all(x.get("phase") == "Idle" for x in st.values()), 20)


def missed_add(s, caller_name):
    """Four devices on a LAN, a serving node outside; d was added to the group, and c missed the add: c's copy of the
    list (epoch 1) lacks d, the others' (epoch 2) have it. Nothing catches up in the lab, so c stays behind the whole
    call. `caller_name` calls the group and the others answer, one by one. Expect each in the call on the relay, hearing
    the three others (nobody dropped on membership, MC002 5), and c's row for d Joined, labelled Unverified (MC002 7)."""
    seeds, ips = lan(s, ["a", "b", "c", "d"])
    a, b, c, d = nodes = devices(s, ["a", "b", "c", "d"], seeds)
    introduce([(n, ips[n.name]) for n in nodes])
    for node in (a, b, d):
        node.group("g1", nodes, epoch=2)
    c.group("g1", [a, b, c], epoch=1)
    caller = {n.name: n for n in nodes}[caller_name]
    others = [n for n in nodes if n is not caller]
    placed = caller.call(*others, group_id="g1")
    s.expect("the group call is placed", placed.get("ok"), placed)
    call_id = placed.get("call_id")
    rang = until(others, lambda st: all(x.get("ringing") == call_id for x in st.values()), 20)
    for name, state in rang.items():
        s.expect(f"{name}: rings", state.get("ringing") == call_id, state)
    for node in others:
        node.accept()
    four = until(nodes, lambda st: all(in_call(x) and x.get("media_path") == "hop" and len(publishers(x)) >= 3
                                       for x in st.values()), 90)
    for name, state in four.items():
        s.expect(f"{name}: in the call on the relay", in_call(state) and state.get("media_path") == "hop", state)
        s.expect(f"{name}: the call did not end", call_row(state, call_id).get("state") == "Joined", state)
    steady(s, nodes, seconds=5, publishers=3)
    for node in nodes:
        st = node.state()
        joined = sorted(r.get("id") for r in st.get("roster", []) if r.get("state") == "Joined")
        if "roster" in st:  # an older node has no roster field
            s.expect(f"{node.name}: the three others joined", joined == sorted(n.account for n in nodes
                                                                             if n is not node), st)
        s.results[f"{node.name}_labels"] = {r.get("id"): r.get("membership") for r in st.get("roster", [])}
        if node is c and "roster" in st:
            label = [r.get("membership") for r in st["roster"] if r.get("id") == d.account]
            s.expect("c: d is labelled unverified, not dropped", label == ["unverified"], st)
    for node in nodes:
        node.leave()
    ended = until(nodes, lambda st: all(x.get("phase") == "Idle" for x in st.values()), 20)
    for name, state in ended.items():
        s.expect(f"{name}: idle after leaving", state.get("phase") == "Idle", state)
    s.results["call_id"] = call_id


def missed_add_member_calls(s):
    """C16 — one device missed an add (missed_add); a member both lists have calls the group."""
    missed_add(s, "a")


def missed_add_added_calls(s):
    """C17 — one device missed an add (missed_add); the one it missed calls. c's list does not have the caller, but
    the invite's copy of the list is newer than c's: c rings (MC002 3) and joins."""
    missed_add(s, "d")


def live_product(s):
    """C11 — a product without calls (live-products LP002): three devices on a LAN take the seat their link names on
    a serving node outside and signal inside the session. Expect each seated; a's data and its signal reach the two
    others, named as a's; b's signal for c is taken by c alone."""
    seeds, _ = lan(s, ["a", "b", "c"])
    a, b, c = live_devices(s, ["a", "b", "c"], seeds)
    live_session(s, [a, b, c], seeds[0])
    time.sleep(1)
    r = a.send_text("hello from a")
    s.expect("a sends data", r.get("ok"), r)
    r = a.signal("trouble")
    s.expect("a signals everyone", r.get("ok"), r)
    r = b.signal("caps", c)
    s.expect("b signals c", r.get("ok"), r)
    def arrived(st):
        return all(got(st[n], "data", a, "hello from a") and got(st[n], "signals", a, "seat_trouble")
                   for n in ("b", "c")) and got(st["c"], "signals", b, "caps")

    states = until([a, b, c], arrived, 15)
    for name in ("b", "c"):
        s.expect(f"{name}: a's data, as a's", got(states[name], "data", a, "hello from a") == 1, states[name])
        s.expect(f"{name}: a's signal, as a's", got(states[name], "signals", a, "seat_trouble") == 1, states[name])
    s.expect("c: b's signal for c", got(states["c"], "signals", b, "caps") == 1, states["c"])
    s.expect("a: not b's signal for c", got(states["a"], "signals", b, "caps") == 0, states["a"])
    s.expect("nothing refused", all(x.get("refused") == 0 for x in states.values()), states)
    s.results["taken"] = {n: st.get("taken") for n, st in states.items()}


def live_forgery(s):
    """C12 — the session's members behind their own symmetric NATs (the relay is the only way): b sends a signal on
    its own stream signed with a key not its own, as one holding the session's key could. Expect a and c to refuse it
    and take nothing from b."""
    seeds, _ = behind_nats(s, ["a", "b", "c"], "symmetric")
    a, b, c = live_devices(s, ["a", "b", "c"], seeds)
    live_session(s, [a, b, c], seeds[0])
    time.sleep(1)
    r = b.forge()
    s.expect("b forges", r.get("ok"), r)
    states = until([a, c], lambda st: all(x.get("refused", 0) >= 1 for x in st.values()), 15)
    for name, state in states.items():
        s.expect(f"{name}: the forgery refused", state.get("refused") == 1, state)
        s.expect(f"{name}: nothing from b", got(state, "signals", b, "caps") == 0, state)


def live_replay(s):
    """C13 — on a LAN: c sends one signed signal twice, byte for byte. Expect a and b to take the first and refuse
    the second."""
    seeds, _ = lan(s, ["a", "b", "c"])
    a, b, c = live_devices(s, ["a", "b", "c"], seeds)
    live_session(s, [a, b, c], seeds[0])
    time.sleep(1)
    r = c.replay()
    s.expect("c replays", r.get("ok"), r)
    # Both: the counts move on the session's I/O as the copies come, the signal reaches the product on its own thread
    # after (a state read between the two saw the replay refused and the first not yet taken).
    states = until([a, b], lambda st: all(x.get("refused", 0) >= 1 and got(x, "signals", c, "caps") >= 1
                                          for x in st.values()), 15)
    for name, state in states.items():
        s.expect(f"{name}: the first taken", got(state, "signals", c, "caps") == 1, state)
        s.expect(f"{name}: the replay refused", state.get("refused") == 1, state)


def live_join(s):
    """C14 — joining in band (live-products LP002): a and b on a LAN in the session their link names; c, whom it does
    not name, takes the seat later and asks with a note. Expect a and b to hear c ask once, with its note, and c to
    hear a and b ask; a admits c (and c, a): c's data reaches a; b refuses c: c is told, by b, and b takes nothing
    from c."""
    seeds, _ = lan(s, ["a", "b", "c"])
    a, b, c = live_devices(s, ["a", "b", "c"], seeds)
    live_session(s, [a, b], seeds[0])
    time.sleep(1)
    r = c.live("game:table-1", seeds[0], [], note="seat 3")
    s.expect("c: seated", r.get("ok"), r)
    states = until([a, b, c], lambda st: asked(st["a"], c) and asked(st["b"], c)
                   and asked(st["c"], a) and asked(st["c"], b), 20)
    for name in ("a", "b"):
        s.expect(f"{name}: c asked once, with its note", asked(states[name], c) == ["seat 3"], states[name])
    s.expect("c: a and b asked", asked(states["c"], a) == [""] and asked(states["c"], b) == [""], states["c"])
    s.expect("a and b: not each other", not asked(states["a"], b) and not asked(states["b"], a), states)
    for one, other in ((a, c), (c, a)):
        r = one.admit(other)
        s.expect(f"{one.name} admits {other.name}", r.get("ok"), r)
    r = b.refuse(c, "the table is full")
    s.expect("b refuses c", r.get("ok"), r)
    time.sleep(1)
    r = c.send_text("hello from c")
    s.expect("c sends data", r.get("ok"), r)

    def arrived(st):
        return got(st["a"], "data", c, "hello from c") and st["c"].get("refused_by")

    states = until([a, b, c], arrived, 15)
    s.expect("a: c's data, as c's", got(states["a"], "data", c, "hello from c") == 1, states["a"])
    s.expect("b: nothing from c", got(states["b"], "data", c, "hello from c") == 0, states["b"])
    s.expect("c: refused by b", [(x.get("from"), x.get("reason")) for x in states["c"].get("refused_by", [])]
             == [(b.account, "the table is full")], states["c"])
    s.expect("no one held", all(x.get("joiners") == 0 for x in (states["a"], states["b"])), states)


def live_own_relay(s):
    """C15 — a host whose mesh serves (circuit and media relay) names its own relay as the link's seat, as a match on
    a LAN with no relay of its own: it seats on it locally, and b and c, whom the link does not name, seat on it
    through it and ask. Expect a to hear b and c ask and b and c each other; all admitted, a's data reaches b and c,
    and b's reaches a and c."""
    seeds, ips = lan(s, ["a", "b", "c"], relays=0)
    a = s.node("a", "a", "--live", "--serve")
    seat = s.addr(a, ips["a"])
    b, c = live_devices(s, ["b", "c"], [seat])
    r = a.live("game:table-1", seat, [])
    s.expect("a: seated on its own relay", r.get("ok"), r)
    for node in (b, c):
        r = node.live("game:table-1", seat, [a], note=node.name)
        s.expect(f"{node.name}: seated on a's relay", r.get("ok"), r)
    states = until([a, b, c], lambda st: asked(st["a"], b) and asked(st["a"], c)
                   and asked(st["b"], c) and asked(st["c"], b), 20)
    s.expect("a: b and c asked", asked(states["a"], b) == ["b"] and asked(states["a"], c) == ["c"], states["a"])
    s.expect("b and c: each other asked", asked(states["b"], c) == ["c"] and asked(states["c"], b) == ["b"], states)
    for one, others in ((a, (b, c)), (b, (a, c)), (c, (a, b))):
        for other in others:
            if asked(states[one.name], other):
                r = one.admit(other)
                s.expect(f"{one.name} admits {other.name}", r.get("ok"), r)
    time.sleep(1)
    r = a.send_text("hello from a")
    s.expect("a sends data", r.get("ok"), r)
    r = b.send_text("hello from b")
    s.expect("b sends data", r.get("ok"), r)

    def arrived(st):
        return (got(st["b"], "data", a, "hello from a") and got(st["c"], "data", a, "hello from a")
                and got(st["a"], "data", b, "hello from b") and got(st["c"], "data", b, "hello from b"))

    states = until([a, b, c], arrived, 15)
    for name in ("b", "c"):
        s.expect(f"{name}: a's data, as a's", got(states[name], "data", a, "hello from a") == 1, states[name])
    for name in ("a", "c"):
        s.expect(f"{name}: b's data, as b's", got(states[name], "data", b, "hello from b") == 1, states[name])
    # Not "nothing refused": what a newcomer sends before it is admitted, its ask aside, is refused (as in C14).
    s.expect("no one held", all(x.get("joiners") == 0 for x in states.values()), states)


# --- The OS's events (audio-resilience ar4, B5) -------------------------------------------------------------------


def says_so(state):
    """I2's read-out: the engine says this device's audio cannot go (the OS has the session, the mic is missing or
    gives nothing)."""
    says = state.get("media", {}).get("says", {})
    return bool(says.get("os_has_session") or not says.get("capture_available", True) or says.get("capture_lost") or
                says.get("mic_missing_ms", 0) > 0 or says.get("mic_silent_ms", 0) > 0)


def expect_fresh(s, node, within=3):
    """I3: after a hang-up `node`'s cross-call ledger is a fresh process's (`audio_state`), within `within` s."""
    end = time.monotonic() + within
    ledger = node.audio_state()
    while not ledger.get("fresh") and time.monotonic() < end:
        time.sleep(0.25)
        ledger = node.audio_state()
    s.expect(f"{node.name}: a clean slate after the hang-up (I3)", ledger.get("fresh"), ledger)


def expect_honest(s, node):
    """I2: within its budget `node`'s engine says its audio cannot go."""
    states = until([node], lambda st: says_so(st[node.name]), HONEST_S)
    s.expect(f"{node.name}: the engine says the audio is taken (I2)", says_so(states[node.name]),
             states[node.name].get("media", {}))


def redial(s, caller, callee, call_id):
    """M7: the call ends and `caller` calls again: both hear each other (I1 at the redial), and neither keeps anything
    from the call before (I3)."""
    hang_up(s, caller, callee, call_id)
    for node in (caller, callee):
        expect_fresh(s, node)
    call_id, _ = place_and_answer(s, caller, callee)
    steady(s, [caller, callee], seconds=3)
    hang_up(s, caller, callee, call_id)
    for node in (caller, callee):
        expect_fresh(s, node)


def taken_without_ended(s):
    """C18 — 2026-11-19 (audio-resilience README § Why) on the lab's network: two devices on a LAN, emulated iPhones
    under that day's rules (a take's "ended" never comes, nothing on the return; the mic works in the background). In a
    call both hear each other; a goes to the background and another app's video takes its audio (a's engine says so:
    I2), the video stops with no "ended", a comes back: both hear each other again within I1's budget; then the redial
    (M7) is heard both ways and leaves a clean slate (I3)."""
    seeds, ips = lan(s, ["a", "b"])
    a, b = devices(s, ["a", "b"], seeds, phone="ios", rules="end:never,return:nothing,mic:works")
    introduce([(a, ips["a"]), (b, ips["b"])])
    call_id, _ = place_and_answer(s, a, b)
    steady(s, [a, b], seconds=3)
    a.os_event("background")
    taken = a.os_event("other_app_audio", "start")
    s.expect("a: the other app takes the audio", taken.get("taken"), taken)
    expect_honest(s, a)
    time.sleep(2)
    a.os_event("other_app_audio", "stop", "no_end")
    a.os_event("foreground")
    expect_heard(s, [a, b], within=RECOVER_S + 1)  # the hearing check's hold (0.6 s) on top
    s.results["ledger_in_call"] = a.audio_state()
    redial(s, a, b, call_id)


def session_rewritten(s):
    """C19 — D8 × M3: someone else in a's process rewrites its live call's session (to playback, to the speaker,
    deactivated; R10). Each time both hear each other again within I1's budget, and a redial after it is heard both ways
    with a clean slate."""
    seeds, ips = lan(s, ["a", "b"])
    a, b = devices(s, ["a", "b"], seeds, phone="ios")
    introduce([(a, ips["a"]), (b, ips["b"])])
    for kind in ("playback", "speaker", "deactivated"):
        call_id, _ = place_and_answer(s, a, b)
        steady(s, [a, b], seconds=2)
        a.os_event("rewrite_session", kind)
        time.sleep(1)
        expect_heard(s, [a, b], within=RECOVER_S + 1)
        redial(s, a, b, call_id)


def os_events_in_a_call(s):
    """C20 — the OS's other events during a live call on an emulated iPhone (B5): a headset and Bluetooth come and go,
    the speaker, media services reset, inactive and back, the assistant, a phone call over ours, and a suspend of the
    whole process (SIGSTOP 3 s, SIGCONT). After each, both hear each other within I1's budget; the hang-up leaves a
    clean slate."""
    seeds, ips = lan(s, ["a", "b"])
    a, b = devices(s, ["a", "b"], seeds, phone="ios")
    introduce([(a, ips["a"]), (b, ips["b"])])
    call_id, _ = place_and_answer(s, a, b)
    steady(s, [a, b], seconds=2)
    events = [
        [("route", "wired_on")], [("route", "wired_off")], [("route", "bt_on")], [("route", "bt_off")],
        [("route", "speaker")], [("route", "earpiece")], [("media_reset",)], [("inactive",), ("foreground",)],
        [("assistant", "start"), ("assistant", "end")], [("os_call", "start"), ("os_call", "end")],
    ]
    for steps in events:
        for step in steps:
            answer = a.os_event(*step)
            s.expect(f"a: {' '.join(step)}", answer.get("ok"), answer)
            time.sleep(1)
        expect_heard(s, [a, b], within=RECOVER_S + 1)
    a.suspend()
    time.sleep(3)
    a.resume()
    expect_heard(s, [a, b], within=RECOVER_S + 1)
    states = {x.name: x.state() for x in (a, b)}
    s.expect("a and b: still in the call after the suspend", all(in_call(x) for x in states.values()), states)
    hang_up(s, a, b, call_id)
    for node in (a, b):
        expect_fresh(s, node)


SCENARIOS = {
    "C1": lan_call,
    "C2": relayed_call,
    "C3": punched_call,
    "C4": link_lost_and_mended,
    "C5": link_lost_for_good,
    "C6": calling_each_other,
    "C7": two_then_three,
    "C8": owner_dies_with_relay,
    "C9": last_one_stays,
    "C10": two_answer_at_once,
    "C11": live_product,
    "C12": live_forgery,
    "C13": live_replay,
    "C14": live_join,
    "C15": live_own_relay,
    "C16": missed_add_member_calls,
    "C17": missed_add_added_calls,
    "C18": taken_without_ended,
    "C19": session_rewritten,
    "C20": os_events_in_a_call,
    "C21": relayed_call_goes_direct,
}

# Run again between versions (CL004): which devices take the older build, each way round.
VERSIONS = {
    "C1": [{"a": "old"}, {"b": "old"}],
    "C7": [{"b": "old"}, {"a": "old", "c": "old"}],
    "C9": [{"b": "old"}, {"c": "old"}],
    "C10": [{"b": "old"}, {"a": "old"}],
    "C16": [{"c": "old"}, {"d": "old"}],
    "C21": [{"a": "old"}, {"b": "old"}],
}


class CommsScenario(Scenario):
    """A scenario whose devices may run an older build (`versions`: node name → "old")."""

    def __init__(self, name, binary, out, node_class, old_binary=None, versions=None):
        super().__init__(name, binary, out, node_class)
        self.old_binary = old_binary
        self.versions = versions or {}

    def node(self, name, ns, *args):
        if self.versions.get(name) == "old":
            binary, self.binary = self.binary, self.old_binary
            try:
                return super().node(name, ns, *args)
            finally:
                self.binary = binary
        return super().node(name, ns, *args)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--node", required=True)
    parser.add_argument("--old-node", help="an older build's node: run the VERSIONS scenarios with it too")
    parser.add_argument("--out", required=True)
    parser.add_argument("--repeat", type=int, default=1, help="run each scenario this many times; every run must pass")
    parser.add_argument("scenarios", nargs="*")
    args = parser.parse_args()
    names = args.scenarios or list(SCENARIOS)
    runs = []
    for name in names:
        base = name.split("@")[0]
        if base not in SCENARIOS:
            print(f"unknown scenario {name}", flush=True)
            return 2
        for i in range(args.repeat):
            runs.append((name if args.repeat == 1 else f"{name}#{i + 1}", base, None))
        if args.old_node:
            for v, versions in enumerate(VERSIONS.get(base, [])):
                for i in range(args.repeat):
                    tag = f"{base}@v{v + 1}" + ("" if args.repeat == 1 else f"#{i + 1}")
                    runs.append((tag, base, versions))
    summary = {}
    for run_name, base, versions in runs:
        s = CommsScenario(run_name.replace("#", "-").replace("@", "-"), args.node, args.out, CommsNode,
                          old_binary=args.old_node, versions=versions)
        began = time.monotonic()
        try:
            SCENARIOS[base](s)
        except Exception:  # a scenario that breaks is a failure, with its trace
            s.failures.append(traceback.format_exc().strip().splitlines()[-1])
        finally:
            s.close()
        summary[run_name] = {
            "ok": not s.failures,
            "seconds": round(time.monotonic() - began, 1),
            "versions": versions or {},
            "failures": s.failures,
            "results": s.results,
        }
        print(f"{run_name}: {'ok' if not s.failures else 'FAILED'} ({summary[run_name]['seconds']} s)", flush=True)
        for failure in s.failures:
            print(f"  {failure}", flush=True)
    with open(os.path.join(args.out, "summary.json"), "w") as f:
        json.dump(summary, f, indent=2, default=str)
    # The container runs as root: what it wrote goes to whoever owns the output folder.
    owner = os.stat(args.out)
    sh(f"chown -R {owner.st_uid}:{owner.st_gid} {args.out}")
    return 0 if all(r["ok"] for r in summary.values()) else 1


if __name__ == "__main__":
    sys.exit(main())
