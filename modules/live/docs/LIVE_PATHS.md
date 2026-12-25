# The live paths

`LivePaths` ([`transport/LivePaths.h`](../transport/LivePaths.h)) owns the path **mechanics** of a session between two
devices. The session itself (hello, bye, glare, busy, keys and sealing, when to add a standby, move or upgrade) stays the
caller's: here that is [`LivePairLegs`](../transport/LivePairLegs.h). They came from pp-cpp-mesh (`mesh/live/`,
`MediaRelayAttach`, `SignalingPunchExchange`) in v0.62.0 with no wire change (pp-specs dependency-graph DG007).

There is one **path set** per session (its tag), many at once. A set's paths are **active** (media is sent on it),
**candidate** (a migration under way), **retiring** (draining after a switch) and **standby** (warm). Each is a link with
the session's control and media channels on it, its kind (direct, punched, relayed), a generation and liveness stamps.

- **Made** by `LivePaths::Create(connectivity, options)` on a wired mesh, or `LivePaths::Create(guest, port, options)` on
  Amp's guest view with a port of its own (`AmpLivePathPort`: no reach; harnesses and tools). It belongs to one wiring,
  as a port does.
- **The protocol is the caller's** (`Options::protocol`, a `LivePathProtocol`: its id, and a policy for the control and
  the media class). There is no default: `Create` answers null without one. The 1:1 transport's is
  `LivePathsTransport::Protocol()`.
- **Open:** `Open(peer_id, LivePathSpec, LivePathSetOptions, within, events, done)` reaches the peer as the spec says
  (the mesh's `PeerReachRequest`, and `relay_only`) and opens control on that link; `done` when control is up. The caller
  says its hello (`SendControl`) and, on the answer, `OpenMedia`: media comes after the session's ack. `within` bounds
  the whole open, up to ready.
- **Serve:** `Serve(on_inbound)` holds an inbound control channel until its first message. `migrate` and `path_add` join
  the set they name (same tag, same peer, live); anything else starts an inbound set the caller `Accept`s or `Close`s. A
  media channel attaches by its link to its path.
- **Move:** `MigrateTo(spec | link)` make-before-break; `AddStandby(spec | link)`, one per set; `SetAutoUpgrade(on,
  backoff)`, by which a direct link to a relayed set's peer moves the set, never back onto the direct link it left for the
  relay. Who drives when both could: the session's offerer (`LivePathSetOptions::offerer`), then the PeerId order.
- **Send:** `Send(frame)`, sealed by the caller, on the active path from any thread; `SendControl(message)` the caller's
  own messages; `State()`, `Counters()`, `SendBudget()` (what the active path may carry now); `Close(say_bye)`.
- **Kept alive:** heartbeats (500 ms active, 10 s standby); silence (1.5 s to fail over, 3 s lost); failover to the
  standby; fall back to the retiring path; a quiet rebind onto another link to the peer (the loss is told only if it has
  not landed within 1 s); the reconnect window (per set, 30 s by default); media de-duped across paths by channel and
  sequence. The timers are live's own (`Options::timers`, by default `LivePathLogic.h`'s constants); a host's settings may
  change five of them (`MeshConfig::path_timers`, by `LiveMeshNetwork::MakePairTransport`). What is timed by one asks the
  paths for it (`LivePaths::Timers`).
- **Relay-only holds everywhere:** the open, the moves and the standbys of a relay-only set refuse a link that is not
  relayed, a rebind takes relayed links only, the upgrade is off, and a peer's move onto a direct link is refused.
- **Events**, on the lane with no lock held: `on_ready`, `on_control`, `on_media`, `on_path_changed`, `on_path_lost`,
  `on_paths_gone`, `on_direct_available`.

**The wire** is the released calls': the protocol's id, classes and policies, and the path messages (`hb`, `migrate`,
`path_add`, `migrate_ack`, `path_release`, `path_release_ack`: [`LivePathMessages.h`](../transport/LivePathMessages.h))
byte for byte, pinned by `live_path_logic_test` and `live_paths_transport_test`. Every other message on the control
channel passes up unread.

## Threads

The state lives on Amp's I/O lane behind one lock of its own, taken inside the lane's and never held around a call out:
events and answers are collected under it and run once it is released. The rest is the mesh's
[THREADING](https://github.com/people-post/pp-cpp-mesh/blob/main/docs/THREADING.md).

- `Send`, `State`, `Counters`: from any thread, that lock only. A frame then goes to the lane, audio and video waiting
  apart, each with its own cap, audio first.
- Every other call on a set posts to the lane.
- `Create`, `Serve`, `Stop`: lifecycle edges; the caller waits for the lane.
- The timers run on a tick of the lane, on Amp's clock or `Options::timer_clock` (a monotonic one in a product, whose Amp
  clock follows the wall clock).

## Lifetime

Everything here holds the mesh host's `AmpGuest`, which is good until the host stops. So it goes **before the mesh
stops**, and also before a start or an attach that puts another stack in the first's place under a running host. That
is a stop for what held the first, in the same order.

- `LivePaths::Stop` (and its destructor) takes the tick and the link listener off the lane, answers every `done` still
  pending `NotStarted` (one still queued on the lane too), and ends every set. Paths someone still holds after it reach
  nothing: each call answers `NotStarted`.
- A set's handle (`LivePathSet`) holds the service weakly.
- `SignalingPunchExchange`: its bursts' completions hold a ticket (`alive_`) that its destructor invalidates.
- `LiveMeshNetwork` makes the pair transport on them. `LiveHost::StopTransport` stops it before the mesh stops;
  `ReleaseTransport` frees it, which may come after: a stopped transport touches nothing of the mesh.

Tests: `LivePathsTransportTest.AReleasedTransportRunsNothingOnTheLane`, and `live_replaced_stack_test` on two real mesh
hosts.

## Errors (`LivePathErr`)

| Code | Meaning |
|------|---------|
| `NotStarted` | the live paths are stopped |
| `BadRequest` | no peer or tag; a call on the wrong kind of set (media on an inbound set); bytes that are no media frame |
| `NoAddress` … `Timeout` | the port's open, as the mesh's `PortOpenErr` (the chain in `message`) |
| `AlreadyOnLink` | a move to the link the set already rides |
| `InProgress` | a migration or standby add is under way |
| `NotReady` | no live path to move or send on (not ready, or reconnecting) |
| `StandbyPresent` | the set has its one standby already |
| `PeerRefused` | the peer answered `migrate_ack` no (its reason in `message`) |
| `RelayOnly` | the link is direct or punched and the set is relay-only |
| `Closed` | the set was closed, or a channel ended before the step finished |

A set's end comes as `on_paths_gone(LivePathsGone)`: `Timeout` (not ready in time), `LinkLost`, `ClosedByPeer` or `Closed`
(before ready), `ReconnectWindow` (a ready set that found no path in time: a dropped session).

## Trying them

`testing/LivePathsHarness.h` (`LiveCallEnd`) is a minimal session on the paths for tests; `live_path_messages` is the
[fuzz target](../../../docs/BUILD.md#fuzz-targets) of what the peer sends on the control lane; the lab's C21 moves a
relayed call onto a direct link while media flows ([tools/lab](../../../tools/lab/README.md)).
