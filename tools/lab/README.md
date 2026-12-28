# Comms' lab

What calls do on real sockets, NATs and time, and between this build and older ones — which the fake-network
simulator and its golden traces cannot show. Why and how it was decided: [comms-lab](../../projects/comms-lab/)
(CL001–CL004). Run nightly on `main` (`.github/workflows/lab-nightly.yml`); informational until 2026-12-25, then
soft-required before a tag.

- **`pp-comms-lab-node`** (`CommsLabNode.cpp`; `-DPP_COMMS_BUILD_LAB=ON`, which builds the modules' `testing/` kits
  for the in-memory stores, with or without the tests): the call stack a product runs — `CallStack` and
  `CallUiBackend` on a `MeshHost` (the mesh's connectivity, the media relay client, the call-media transport, the media
  engine) — over in-memory stores and calls' own fakes for what it asks of chats and groups (no records are in it), and
  with no devices: the engine sends silence every 40 ms, as for a mic that gives nothing (V067), so frames flow and are
  counted. Call control goes through a file per message in the peer's inbox folder (`--inbox`, on the lab's shared
  output: a stand-in for a product's delivery; its form is `CommsLabControl.h`'s, and stays, so older nodes read it); media and its control channel go over the mesh. With `--serve` it is a
  serving node instead (circuit and media relay): the devices' seed and their group calls' relay.

  With `--tone N` a calling node has devices (`CommsLabAudio.cpp`; B1 and B5 of pp-cpp-media's project
  audio-resilience): media's fault backend,
  whose mic sends the hearing check's tone N (`kHearingToneHz`: 440, 560, … 1280 Hz) and whose speaker's tone is read
  back, with the engine's hearing check on — so `state` says whose tone this device hears, and a call that passes on
  counters but nobody hears shows. With `--phone ios|android` too, an emulated phone (media's `EmulatedIosPhone` /
  `EmulatedAndroidPhone`: the emulator's rules R1–R18 and A1–A9) moves those devices, and the OS's events are commands;
  `--rules` picks the iPhone's variants (`end:never,return:nothing,mic:works`: the words of `AudioSequence.h`).

  Commands on stdin, answers on stdout, one JSON object per line (the lab's contract: commands and fields are added,
  never renamed or removed, so an older tag's node answers a newer lab):

  | In | Out |
  |---|---|
  | `{"cmd":"contact","account":A,"peer":P,"multiaddr":M}` | `{"event":"contact","ok":…}` (a person this device knows, and the 1:1 chat a call to them starts from) |
  | `{"cmd":"group","group_id":G,"members":[A,…],"epoch":E}` | `{"event":"group","ok":…}` (a group's chat; this device is a member. `epoch`, optional: this device's copy of the list, newer the higher — a peer's copy with a higher one is newer; nothing catches up in the lab) |
  | `{"cmd":"call","to":[A,…],"group_id":G}` | `{"event":"call","ok":…,"call_id":…}` (`group_id` optional: one person's call, or a group's) |
  | `{"cmd":"accept"}`, `{"cmd":"decline"}` | `{"event":"accept","ok":…,"call_id":…}` (the top ring) |
  | `{"cmd":"leave"}` | `{"event":"leave","ok":…,"call_id":…}` (the active call) |
  | `{"cmd":"watch"}` | `{"event":"watch","ok":true}` (count media afresh: frames in and out, the longest gap, per stream) |
  | `{"cmd":"network"}` | `{"event":"network","ok":true}` (the device's network moved: what a monitor tells the mesh and the calls) |
  | `{"cmd":"state"}` | `{"event":"state",…}`: `phase`, `active_call_id`, `media_status`, `media_take`, `media_path`, `path_kind`, `recovery`, `ringing`, `participants` (`id`, `stream`, `quiet`, `hearing`: `heard`, `reconnecting` or `cant_hear`), `roster` (the active call's rows but this device's: `id`, `state`, `membership`: `member`, `guest` or `unverified` by this device's copy of the group's list), `calls` (each call seen: `state`, `end_reason`), `media` (`tx`, `rx`, `streams`, `watch`: `rx`, `tx`, `max_gap_ms`, `streams`). With `--tone`: each participant's and each stream's `heard` (`tone`: the tone in what this device plays of them, 0 for none; `level`, `since_ms`), and `media`'s `played` (the speaker: `tone`, `level`) and `says` (I2's read-out: `os_has_session`, `capture_available`, `capture_lost`, `mic_missing_ms`, `mic_silent_ms`, `reconcile_device`) |
  | `{"cmd":"snapshot"}` | `{"event":"snapshot",…}` (the mesh: `links`; a serving node: `relay_sessions`, `relay_participants`) |
  | `{"cmd":"quit"}` | exits 0 |

  With `--phone` (B5's table), each answered `{"event":<cmd>,"ok":…}`; `args` is a list of words:

  | In | Plays |
  |---|---|
  | `{"cmd":"other_app_audio","args":["start"\|"stop","mixable"?,"no_end"?]}` | another app's media in front (D1, D2). iOS takes it only with the app not in front (R3: the user switched to it; `taken`: false otherwise); `stop` with `no_end` sends no "ended" for this take. Android: `no_end` at `start` is a loss for good (A2). `mixable` takes nothing (the emulator has no ducking) |
  | `{"cmd":"os_call","args":["start"\|"end"]}` | a phone call over ours (D1) |
  | `{"cmd":"assistant","args":["start"\|"end"]}` | a take with no "ended" (D2; Android: a transient loss) |
  | `{"cmd":"route","args":["bt_on"\|"bt_off"\|"wired_on"\|"wired_off"\|"speaker"\|"earpiece"]}` | D3 (the speaker: the user's tap, through the engine) |
  | `{"cmd":"media_reset"}` | D4 (iOS) |
  | `{"cmd":"inactive"}`, `{"cmd":"background"}`, `{"cmd":"foreground"}` | D5 (`inactive`: iOS) |
  | `{"cmd":"revoke_mic"}` | D7 on iOS: the permission denied from now on. A real phone ends the app for it, and on Android the node is killed mid-call: the lab kills the node (`CommsNode.kill`) |
  | `{"cmd":"rewrite_session","args":["playback"\|"speaker"\|"deactivated"\|"earpiece"]}` | D8 (iOS, R10) |
  | `{"cmd":"audio_state"}` | the cross-call ledger (B2) with `fresh` (I3: it equals a fresh process's) and `differences`; with `--phone`, `phone` (the model: `active`, `holder`, `app`) |

  `suspend` / `resume` (D5: the OS suspends the app) are not commands: a stopped process reads nothing. The lab sends
  `SIGSTOP` and `SIGCONT` to the node's pid from outside (`CommsNode.suspend` / `resume`: `ip netns exec` execs the
  node, so the pid `Popen` holds is the node's); while stopped it runs nothing and its sockets age. A node sent either
  as a command answers with an error saying so.

  With `--live` it is a product without calls instead ([live-products](../../projects/live-products/) LP002;
  `CommsLabLive.cpp`): a data-only `LiveHost` on the device's media relay client and one session that takes the seat
  its `live` command names and signals inside the session, signed with the device's key. Its commands:

  | In | Out |
  |---|---|
  | `{"cmd":"live","session":S,"relay":M,"members":[{"id":A,"identity_key":H},…]}` | `{"event":"live","ok":…}` once the seat on the relay at `M` is taken (the members the link names, each with the key it signs with) |
  | `{"cmd":"member","id":A,"identity_key":H}` | `{"event":"member","ok":…}` (one more; a second key for an admitted id is refused) |
  | `{"cmd":"send","text":T}` | `{"event":"send","ok":…}` (data on the product's channel 2) |
  | `{"cmd":"signal","kind":"caps"\|"trouble","to":[A,…]}` | `{"event":"signal","ok":true}` (in band, to everyone or to `to`) |
  | `{"cmd":"forge"}` | `{"event":"forge","ok":…}` (a caps signal on this device's stream, signed with another key) |
  | `{"cmd":"replay"}` | `{"event":"replay","ok":…}` (one signed caps signal sent twice, numbered ten minutes ahead: replay last) |
  | `{"cmd":"state"}` | `{"event":"state",…}`: `session`, `seated`, `taken`, `refused` (in-band signals), `signals` (`from`, `kind`), `data` (`from`, `text`) |

  Flags: `--port N`, `--seed <multiaddr>` (repeatable), `--inbox <dir>`, `--serve`, `--live`, `--tone N` (0–7),
  `--phone ios|android` (needs `--tone`), `--rules <variants>` (needs `--phone ios`). Its `ready` line carries
  `identity_key` (hex) in the live mode. It prints
  `{"event":"ready","peer_id":…,"account":…,"listen":[…]}` first; its log (stderr) names each command and teardown step.
- **The machinery is pp-cpp-amp's** (`tools/lab` there; this build fetches it): `netlab.py` (namespaces, NAT and core
  routers, netem, conntrack, the scenario), `labnode.py` (drives a node), the container, `nightly_issues.py`. Here:
  `lab.py` (`CommsNode`, the shapes, the scenarios, the version runs), `run.sh`, and `Dockerfile` (comms' layer on the
  container: the libraries the node links that the base lacks).

`tools/lab/run.sh <pp-comms-lab-node> [--old-node <older node>] [--repeat N] [scenario …]` (needs Docker; `BUILD_DIR`
says which build fetched Amp's machinery, default `build/`; logs, inboxes and `summary.json` in `LAB_OUT`, default
`./lab-out`). With `--old-node`, each scenario in `VERSIONS` runs again once per line there, the named devices on the
older build (`C7@v1`, …).

Every call case's `steady` also checks hearing: each current device hears every other current device's tone (`lab.py`
`devices` gives each its own; an older build sends silence and says nothing, so it is left out). A case that passes on
counters and fails on hearing is a finding.

| Scenario | Shape | Expect |
|---|---|---|
| C1 | Two devices on one LAN behind a router; a serving node outside | A 1:1 call placed and answered: both in the call, media both ways (no gap past 400 ms), the hang-up ends it on both sides (`LocalLeave`, `RemoteEnded`) |
| C2 | Each device behind its own symmetric NAT; a serving node outside | The call connects over the relay; media flows both ways |
| C3 | Each behind its own cone NAT, two core routers between, 20 ms per access link; a serving node in the middle | The call connects (over a circuit), then moves onto a punched link within 20 s, with no gap past 1 s |
| C4 | C1's; one device loses its network (every UDP datagram) for 8 s | Both show the call Reconnecting; the link comes back, the call goes on, media flows again |
| C5 | C1's; one device loses its network for good | Past the reconnect window the call ends on both sides |
| C6 | C1's; both press Call before either invite lands | One call (the lower id), nothing rings, both in |
| C7 | Three devices on one LAN; a serving node outside; a group call | The first answer makes a 1:1 call; the third's moves the call onto the relay, the pair's media closing at the seat's commit (no gap past 2 s at the two who were on the pair); each hears the two others |
| C8 | C7's with two serving nodes; the call's owner and its relay die at once | The two left, nothing heard from the owner for the gone window, probe the owner and each other (S5e 6d; 15 s budget), take the owner as gone, and the new owner moves the group to the other relay: both in the call again, hearing each other (about 50 s after the owner died) |
| C9 | C7's; two of the three leave | The last one stays in the call, waiting for the others (V053); one who left joins again from the group's call button while it lasts: both in the same call, hearing each other |
| C10 | C7's; both invitees answer at the same moment | All three in the call on the relay: one whose pair the owner's relay take closed while its own count said two waits for the group's relay and takes the one the owner named (LS009 change 1, amended 2026-12-11) |
| C11 | Three live-mode devices on one LAN; a serving node outside | Each takes the seat; a's data and its signal reach b and c as a's; b's signal for c reaches c alone; nothing refused |
| C12 | Three live-mode devices, each behind its own symmetric NAT | b's forged signal (its stream, another key) is refused by a and c, and nothing from b is taken |
| C13 | C11's | c's signal sent twice: a and b take the first and refuse the second |
| C14 | C11's; the link names a and b, not c | c, seated later, asks with a note: a and b hear it once, and c hears them ask; a and c admit each other and c's data reaches a; b refuses c, which is told by b, and b takes nothing from c |
| C15 | Three live-mode devices on one LAN, no serving node; a's mesh serves (`--live --serve`) and the link names a's own relay | a seats on its own relay; b and c, whom the link does not name, seat on it through a and ask; a hears both ask and they each other; all admitted, a's and b's data reach the two others |
| C16 | Four devices on one LAN; a serving node outside; d was added to the group and c missed the add (c's list, at an older epoch, lacks d); a calls the group | Each in the call on the relay, hearing the three others: nobody dropped on membership (membership-convergence MC002 5); c's row for d Joined, labelled `unverified` (MC002 7) |
| C17 | C16's; d, whom c's list lacks, calls the group | c rings anyway, since the invite's copy of the list is newer than its own (MC002 3); then as C16 |
| C18 | C1's, the devices emulated iPhones under 2026-11-19's rules (no "ended", nothing on the return, the mic works in the background) | In a call, a goes to the background and another app's video takes its audio: a's engine says so within 2 s (I2); the video stops with no "ended" and a comes back: both hear each other within I1's budget; the redial is heard both ways and both ledgers are fresh after each hang-up (I3) |
| C19 | C1's, emulated iPhones | D8 × M3: a's live session rewritten to playback, to the speaker, deactivated: each time both hear each other again, and a redial after it is heard with clean slates |
| C20 | C1's, emulated iPhones | In one call: a headset and Bluetooth come and go, the speaker and back, media services reset, inactive and back, the assistant, a phone call over ours, then a's process suspended 3 s (SIGSTOP / SIGCONT): after each both hear each other within I1's budget; the hang-up leaves clean slates |
| C21 | C3's, each device dropping what comes from the other's NAT until media has flowed 10 s | The call stays on the relay while they are dropped; then it moves onto a direct link make-before-break while media flows: no gap past 250 ms, no frame lost |

Versions (`VERSIONS` in `lab.py`): C1 with either device older, C7 with the joiner older or the two others older, C9
with the rejoiner or the one who stayed older, C10 with an answerer or the owner older, C16 with the device that missed
the add or the one it missed older. C21 with either device older. C11–C15 have no older runs: no released build has the
live mode, and calls do not use the signal channel. C17 has none either: an older lab node holds no copy of a group's
list (`epoch`), so its invites carry none and the device behind would not ring. C18–C20 have none: an older node has no
devices and no emulated phone.

## What it found (2026-12-10, its first runs)

- **A relay that dies goes quiet before its transport is found lost** (C8): the cut-off (V067 8: everyone stopped at
  once) put the session's path in Recovering(NeverHeard) a second before the seat's loss, which the path then ignored —
  so S5e 6d's check (the seat lost for the gone window) never held, and the two left reattached to the dead relay for
  good. The seat's loss now replaces the quiet as the reason (as the pair's link loss does), and C8 recovers.
- **The owner's probe waited out a whole reach, after a window that started late** (C8): the dead relay's transport
  was found lost about 25 s after it died, the gone window (30 s) counted from then, and the dead owner's reach took
  40–75 s more to give up: the group was back 80–106 s after the owner died. Now the window counts from the owner's
  last frame, the probe has a 15 s budget (`kOwnerProbeBudgetMs`; a device not reached by then counts as unreachable,
  and the probe's reach races the relay circuit), and the group is back in 48–51 s (Hongwei, 2026-12-10: shorter).
- **The 2 → 3 move is clean**: over the move, the two who were on the pair hear the others with no gap past 81 ms.
- **A link lost on a 1:1 call reads Reconnecting, not a quiet peer**: while our own path recovers, nobody is dimmed
  (V067's pause); a 1:1 peer reads quiet only while the link stays up and their frames stop.

Next: a device whose address changes mid-call (the `network` command and a new address in its namespace), a group
member cut off who asks back in (V067 8), calls under loss and narrow links (netem), and a mixed-version group call
over a relay that a member's own device serves.
