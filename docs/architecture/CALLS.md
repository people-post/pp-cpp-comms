# Call domain architecture

<!-- Moved here from the app's repo with the comms modules, 2026-12-06; earlier history is there. -->

**Tier:** architecture

**Product north star:** **HTTP + peer mesh**. Call media → **AMP** (hard-required); libp2p retained for PeerId/crypto only. There is no SDP / ICE signaling: a control type a build does not know is ignored.

**The designed call domain** — planes, layer ownership, topology rules, who owns a call's state. History (what landed when, extraction steps, device findings) lives in [`projects/p2p-av-calls/`](../../projects/p2p-av-calls/).

**Open delivery work:** [`projects/p2p-av-calls/`](../../projects/p2p-av-calls/).  
**Product ADRs:** [DECISIONS.md](../../projects/p2p-av-calls/DECISIONS.md) (through **V068** — V038 N=2 circuit for NAT, SoftMigrate N≥3 only; V049 simultaneous dial on Accept; V067 per-participant liveness; V068 when a rotated key is sealed with).  
**Host receive / QoS matrix:** [HOST_RECEIVE_POLICY.md](../../projects/p2p-av-calls/HOST_RECEIVE_POLICY.md) (V032 + V034 video frames / hop audio-priority drop).  
**Transport session machines:** [SESSION_MACHINES.md](../../projects/p2p-av-calls/SESSION_MACHINES.md) (V033).  
**SFU / mesh hop:** [pp-cpp-mesh](https://github.com/people-post/pp-cpp-mesh) (`media_relay`).  
**Hop dialability:** [pp-cpp-mesh `projects/media-hop-reachability/`](https://github.com/people-post/pp-cpp-mesh/tree/main/projects/media-hop-reachability).

Do **not** restate the full product decision table here — link DECISIONS. Promote wire/disk shapes to `contracts/` when they harden. Dogfood “what works this week” lives only in project [CURRENT_STATE.md](../../projects/p2p-av-calls/CURRENT_STATE.md).

---

## Call lifecycle

What the device shows about calls is a **projection of its calls** ([`LiveCalls`](../../modules/calls/LiveCall.h)), not a separate state machine. Each `LiveCall` has a call state (Calling / Ringing / Accepting / Joined / Ended, driven by the session workflow) and its own media progress (the path its join picked, the session's path as last reported, and whether it was live; the Status is a projection of them: `CallMediaStatusOf`, S5e step 5), and, once a 1:1 call's media failed for good, its end record (S5e step 3). `LiveCall::Phase()` projects them to the `CallPhase` the chrome paints (`Idle`, `Ringing`, `Accepting`, `OutboundCalling`, `JoinedLocal`, `MediaConnecting`, `InCall`); `LiveCalls::Phase()` is the shown call's (the active call, else the ring). The UI's events go to `CallSessionManager::Apply(event)` (the ring seen or lost, accept / decline / leave); the media paths report their progress to `LiveCalls` themselves (`Note*` through their arming ports). How the bytes flow is the session's path (live's `LiveSessionPath`, LS009 machine 2), stepped by the call's two paths.

| Owner | Responsibility |
|-------|----------------|
| **LiveCall / LiveCalls** | Per call: call state, the pick and the path view; projections (`Phase`, `MediaStatus`, `MediaTake`, `Shown`); path gates from the pick (`AllowsDirectPath` / `AllowsHopPath` / `SoftMigrateMayArm`, `ArmedPlanner`); change hook |
| **CallSessionManager** | UI intents (`Apply`: Accept dedupe, Decline, Leave; start / accept / decline / leave, mic / camera) and inbound call control (`ApplyInboundControl`: who may send what, then the workflow and the call's media); owns nothing — it drives the device's parts |
| **CallDevice** | the parts and their wiring: the workflow, `LiveCalls` and each call's media (building its paths), the hop service, the seat and doorway it borrows from the lent `LiveDevice`, the control client, the media keys, billing, reach signals; the answerer kick after accept and the peer-reconnect restart; routes the parts' events; what the device shows (published by the stack) |
| **CallStack** | Publishes the projection in `CallUiState`; on a change refreshes chrome (UI) and wakes the call-scoped listen when `WantEphemeralListen` (a call is shown) flips |
| **CallPresenter**, **CallController** (the app's) | The call screen: the presenter decides what it shows from `CallUiBackend` and runs the buttons, the controller renders it |
| **CallDirectPath** | Media-key defer, channel connect/retry; reports progress, connected, handed to a hop, failed, gave up, peer reconnected, deferred and key ready as `DirectReport` events on the calls owner's queue — the device moves `LiveCalls` on them, and starts the deferred answerer itself once its key is ready |
| **LivePairPath** | The outbound 1:1 bundle: per attempt reach a link then open the bundle; watchdog, 5 retries, fresh-link feedback (a stale link after a failed attempt is dropped) |
| **LiveDoorway** | Device level (V056; live's, held by `LiveDevice`): owns the call-media transport's inbound handler — a hello is an event on the calls owner, parked until its epoch key is available, then handed to the call's 1:1 path (`LiveInboundPorts::on_accepted`) |
| **PeerReachCoordinator** | Call-agnostic link establishment to one peer (dial → circuit → punch, seed park); `Reach` / `Await` modes. A pair's is owned by its `LivePairPath`; a group's member probe has its own (`LivePeerProbe`) |
| **ILiveTransport** | 1:1 `/pp/realtime/1.0.0` — `LivePathsTransport` / `LivePairLegs` on the live paths (one transport entry per protocol) |
| **ConversationsHub** | Call-scoped listen + mDNS as **call-driven** commands (`WantEphemeralListen`), not tick side effects |

The projection, per call (first match wins for a Calling / Joined call):

| Call state | Media progress | Phase |
|------------|----------------|-------|
| Ringing / Accepting / Ended | — | `Ringing` / `Accepting` / `Idle` |
| Calling / Joined | live | `InCall` (once live, a Reconnecting Status keeps it) |
| Calling | — | `OutboundCalling` (nobody answered yet) |
| Joined | a connecting Status, or we placed the call | `MediaConnecting` |
| Joined | — | `JoinedLocal` (our accept landed; no path picked yet: Status `None`) |

### Ringing handling

Ring chrome is the **ring `LiveCall`** (the newest Ringing / Accepting call), not a free-standing UI poll of `TopPendingInvite`. The controller may observe pending invites to paint labels, but phase / listen / Accept sequencing follow the calls.

```mermaid
sequenceDiagram
  participant WF as CallSessionWorkflow
  participant CSM as CallSessionManager
  participant Stack as CallStack
  participant Hub as ConversationsHub
  participant Ctrl as CallController
  participant UI as Shell_RemountCallChrome

  WF->>WF: inbound invite → LiveCalls AdmitInvited (Ringing)
  WF-->>Stack: calls changed
  Stack->>Hub: WantEphemeralListen=1 (IO only)
  Stack->>Ctrl: chrome refresh (UI)
  Ctrl->>UI: RemountCallChrome (mount only)
  Note over Ctrl,UI: Never full SyncLayout for ring/Accept overlays
  UI->>Ctrl: Accept / Decline click
  Ctrl->>CSM: Apply(AcceptClicked / DeclineClicked) on the calls owner
  alt Accept
    CSM->>WF: AcceptInvite (LiveCall Accepting; the seed park is asked for, not waited on)
    Stack->>Ctrl: chrome refresh (ring suppressed)
  else Decline or expire
    CSM->>WF: DeclineInvite → LiveCall Ended → Idle
  end
```

| Rule | Why |
|------|-----|
| An admitted invite → `Ringing` | The ring is the LiveCall's; arms the call-scoped listen via `WantEphemeralListen` |
| The call surface's state steps live in the calls layer | `CallUiBackend::Settle` takes them on every surface refresh (invite seen / cleared, the orphan leave after a restart, the connect-health poll) and returns what to show (none / ringing / answering / in call); the GUI only renders it, and a headless driver (an app probe) runs the same steps |
| Accept on the calls owner, never the click thread | The click only posts; the ring is suppressed from the click (`accepting_call_id`) until the accept answers |
| Accept starts the seed park and does not wait for it | The park makes us reachable for the caller's circuit, which is tried only after our `call_accept` reaches the caller. The accept names the relays we hold a reservation on then (`circuit_parked`, [H013](https://github.com/people-post/pp-cpp-mesh/blob/main/projects/media-hop-reachability/DECISIONS.md#h013--the-callee-advertises-where-it-is-parked)) and the caller's circuit tries those first; a relay waits about 3 s per StartBridge for our link, so a park landing a moment later still serves it. Waiting for it would hold every answer for as long as a silently-gone seed takes to time out. Only seeds a reachability probe *failed* to dial are left out of the park and the rendezvous surface — a device that never probed (client role: every phone) has not learned they are unreachable. The park redials a lost seed dial and gives up early when no seed can land (pp-cpp-mesh v1.1.0) |
| A second Accept click while one is in flight is not a second accept | Dedupe on the in-flight call id |
| Accept fail → back to `Ringing` | The workflow puts the call back to Ringing; `last_error` for the GUI |
| Decline / TTL expire / `call_ended` → `Idle` | The call closes; listen stops when nothing is shown |
| Calling each other at once (1:1 invite from the peer our own unanswered call goes to) | No ring: both sides keep the call with the lower call id (same choice on each side, no message). The side whose call lost answers the winner as its own was placed (voice / video) and leaves its own with `LiveCallEndReason::Merged` (no history entry); the winner's side swallows the losing invite (stored Ended, so a redelivery is ignored) — `CallSessionWorkflow::CrossedCall`. The losing invite may land only after the loser already answered (a relay delivers it late): within 10 s of our call's start, an invite with a higher call id from the peer our answered 1:1 call goes to (for a group's invite: our call of that group someone joined, V053) is swallowed too and never rings over the call (`CrossedAnsweredCall`) — answering it ended the call both were in and joined one the peer had left (app lab `calling_each_other_at_once`, 2026-11-11) |
| Calling someone whose call rings here | Is answering it (`CallSessionManager::StartCall`) — not "decline the incoming call first" |
| Same-call duplicate pending | Keep in-call chrome; do not flip back to ring |
| Wire before durable Joined/pending (V045) | `CallInvite` / `CallAccept` / `CallDecline` succeed on the wire before Upsert Joined/Ringing/pending or a path arms; local Decline `EndCallLocal` like expire |

How the ring shows on screen — the chrome's mounts, the words of a ring over a call, the call back offered after — is the app's.

Instrument: INFO `[LiveCall] status=… phase=… reason=…` (and `admit` / `accepting` / `joined` / `close`) and `WantEphemeralListen=` so “no AcceptIncoming” vs “Accept ok, media stuck” is obvious on Android (release emit floor promotes INFO → WARNING for `adb logcat -s pp-browser:W`).

**State + Status ([V037](../../projects/p2p-av-calls/DECISIONS.md#v037--calllifecycle-state--status-one-planner-armed)):** `CallPhase` is the chrome/shell State, projected from the call; `CallMediaStatus` (None, Connecting, Live, Reconnecting) is projected too, from the call's pick and the session's path (S5e step 5, LS009 change 9), and arms nothing: the pick arms exactly one path (change 8). The screen's words while connecting come from the path's relay take (`CallMediaTakeOf`: Waiting, Attach, Move). Late path work drops by the path's epoch and the relay take's number, and a stop commits nothing (the media cancel generation is gone, S5e step 4).

Invite TTL / cancel (wire ageing, `call_ended` to Ringing peers) lives under [Two planes](#two-planes).

### The phone's call screens

Android's call notification, CallKit with the default PIN and the call alert with a custom one are the app's (`CallSystemUiBridge`, the platform layer).

### Thread policy

| Work | Thread | Why |
|------|--------|-----|
| Rml click / `DirtyCallChrome` / `RemountCallChrome` | UI only | Return immediately; **never** full-shell `SyncLayout` for call overlays (Samsung hit-test) |
| `AcceptInvite` / `DeclineInvite` / `LeaveCall` / send prep | Worker Critical/Normal | Posted by lifecycle; Leave uses Critical |
| Prefetch / circuit / dial wait / `Connect` | Worker | Seconds-scale waits; aborted via `connect_generation_` on Leave |
| Call-scoped `ListenOn` / Wire / mDNS | Worker → asio | Driven by lifecycle `WantEphemeralListen`, not inventing policy from tick alone |
| `MediaEngine::StartDuplex` / `Stop` | **Calls owner** | Stop is called from the calls owner (`kMediaSessionsOwner`); it returns at once, and the session's capture/playout threads, devices and codecs are released on the session's own retirement thread (`FinishRetired`), so a hung device or hardware codec never holds the owner (L016) |
| Hub / process shutdown | UI | Stop+join ringtone → Abort circuit → Detach media_relay → `LeaveCall` (CallEnded) → `PrepareForTeardown`; Detach **before** `MediaEngine::Stop` so SFU `BlockingWrite` cannot hang quit. Ringtone join must precede `Backend::Shutdown` / `SDL_Quit` (accept-dialog quit hang). |
| Chrome refresh (`RefreshPendingRing` / `SyncShellState` / ringtone) | **Always hop to UI** + `apply_chrome_update` (Remount / DirtyCallChrome) + `RequestForceFrame` | Safe from worker **and coordinator**; Present depends on the app's UI delivery (mailbox liveness), not user input. Ringtone: `CallRingtone` loops `assets/sounds/call_ring.wav` on desktop **and** mobile; UI/Accept `Stop` is async (joinable reaper, never bare `.detach()`); `StopAndJoin` only on app shutdown. The speaker is a shared `MediaDeviceArbiter` lease, so ringing a second invite mixes over call audio; opens / closes are serialized on the arbiter's device thread (no ringtone-close vs call-open race). Caller ringback (`Tone::OutgoingRingback`, 450 Hz 1 s / 4 s, earpiece on phones) plays while `OutboundCalling`; its worker owns the phone audio-session activate / release per generation (fast cancel-redial safe), and call media waits for `CallRingtone::WaitUntilRingbackSessionReleased` before activating its own session. |

### Scenario matrix (v1)

| Scenario | Behavior |
|----------|----------|
| Incoming ring | `InviteSeen` → `Ringing`; Dirty-only chrome; listen desire on |
| Accept | Immediate `Accepting` + dismiss ring chrome + Connecting bar; worker AcceptInvite; suppress ring for accepting id |
| Decline / expire | Idle; listen desire off when no call |
| Outbound unanswered | Offerer `OutboundCalling` with no media past invite TTL (`kDefaultCallInviteTtlMs`) → auto-Leave; clears sticky Calling bar |
| Conflict (2nd invite) | Conflict copy (who is calling, which call ends); Accept leaves other local call first; single active call; "Call {name} back?" once the call taken is over (V064) |
| Leave / remote end | Idle; `StopCallMedia` (the call is being left — `LiveCall::IsLeaving` — then Detach SFU and SDL Stop) on UI; LeaveCall on Critical. Every end names its reason at the source (`LiveCallEndReason` on the call's `LiveCall`). When the peer ended or declined a call this side had placed or was in (not a ring it withdrew), the UI shows it once: "*name* ended the call" / "*name* declined the call" |
| Answerer without the key | The key rides the invite (S5e step 2): a keyless invite's connect fails at once, and the call ends |
| Connect fails (either role) | A 1:1 call **ends** (LS009 change 1, S5e step 3): `LiveCallEndReason::MediaUnavailable`, its failure (kind, missing mic, unreachable seed) kept as the `LiveCall`'s end record (`LiveCalls::LastFailed`, the UI's `FailedCallId` / `FailedCall`), the peer told by the leave (`RemoteEnded`). The app keeps its failed page ("Call again" is a new call). A group call's failed leg waits for its relay (the path's take: Waiting; the relay its owner named, if this device recorded one while its own count said two: LS009 change 1, amended 2026-12-11) and leaves when the attach wait runs out |
| Listen fail / no bound port | Surface error; a 1:1 call that cannot connect ends (above) |
| Stack rebuild | A call's 1:1 path is rebuilt only when the call-media transport changes |

**1:1 libp2p chrome ([V037](../../projects/p2p-av-calls/DECISIONS.md#v037--calllifecycle-state--status-one-planner-armed)):** Connected when `InCall` **and** Status is `Live` — not `StartDuplex` alone. A TX-only pair is Live; its health shows no audio and its grace escalates the circuit (`LiveTxOnlyEscalation`). Bridge / hop CompleteAttach report Live to `LiveCalls`; the seat holds no media state ([V036](../../projects/p2p-av-calls/DECISIONS.md#v036--mediaseat--exclusive-media-epoch), lock only per V055).

---

## Two planes

| Plane | Carrier | Job |
|-------|---------|-----|
| **Signaling** | Direct E2E system `ChatPayload` (`call_invite`, `call_accept`, `call_sfu_attach`, …; an unknown `control_type` is ignored) | Roster, invite/accept/leave, media-key epochs, SFU attach hints |
| **Media** | libp2p direct and/or blind `media_relay` | Opus + H264 **video_lo** (V034); app E2E under **one shared call media key** (V004 — encrypt once, hop fans out); SDL I/O |

Signaling rides the same P2P/messaging stack as chat. Media never goes through the chat relay as RTP; the SFU is a **blind forwarder** (no call media keys). Group video is **not** encrypted per subscriber: the publisher seals each AU once under the epoch key; the hop copies ciphertext.

**Invite TTL / cancel:** default ring TTL is 60s. Inbox-delivered invites use relay `created_at` + poll `server_time` (age = server_time − created_at); drop when age exceeds TTL + small slack. Without those samples (direct delivery), wire `expires_at` may be re-armed only if still within skew slack of local now — long-backlogged invites are not re-armed. Cancel/end fans out `call_ended` to Joined **and** Ringing/Invited peers so late inbox delivery can clear the ring.

```mermaid
flowchart TB
  subgraph gui [gui]
    CC[CallController]
    Shell[ShellHost call chrome]
  end
  subgraph feature [feature/calls]
    CP[CallPresenter]
    CSM[CallSessionManager<br/>intents + inbound, over CallDevice's parts]
    L2P[CallDirectPath]
    Topo[CallHopPath]
  end
  subgraph domain [domain/transport, live's]
    Amp[LivePathsTransport / LivePairLegs]
  end
  subgraph lib [lib/calls, lib/media]
    Live[LiveCalls]
    Store[ICallSessionStore]
    Logic[CallSessionLogic]
    Eng[MediaEngine]
  end
  subgraph mesh [pp-cpp-mesh]
    MR[media_relay client]
  end
  Shell --> CC
  CC --> CP
  CP --> CSM
  CSM --> Live
  CSM --> Store
  CSM --> Logic
  CSM --> L2P
  CSM --> Topo
  L2P --> Amp
  L2P --> Eng
  Topo --> Eng
  Topo --> MR
```

---

## Call media paths (1:1 — call-path-resilience)

A 1:1 call's media rides a **path**: control + media channels bound on one link to the peer, either direct (ADP, dialed or punched) or relayed (a nested link over a circuit carrier). The call keeps a small **path set** and moves between paths without restarting — the live paths (`live`'s `transport/LivePaths`) own it, `LivePairLegs` holds the call's session on it, and `CallDirectPath` (calls) decides when to ask (a move or a standby by link kind, the upgrade on or off). The paths and their wire: [LIVE_PATHS](../../modules/live/docs/LIVE_PATHS.md). Decisions: [projects/call-path-resilience/DECISIONS.md](../../projects/call-path-resilience/DECISIONS.md).

| Path | Meaning |
|------|---------|
| **active** | TX goes here; RX is taken from every path of the call (transport-side seq de-dupe) |
| **candidate** | Being brought up by a migration (make-before-break) |
| **retiring** | The previous active path, drained until the driver's `path_release` is acknowledged |
| **standby** | A warm fallback path (bound channels, 10 s heartbeat) — relayed preferred. Either what a migration left behind, or added on purpose: the offerer of a call Live on a direct / punched path adds a relayed one (`path_add`, K003 — best-effort, a loaded relay refuses the least needed first) |

| Situation | Behaviour | Home |
|-----------|-----------|------|
| Leg start, the peer's dial key held by a dial still in flight | The first path opens on any Connected link to the peer (direct first, then the relay carrier); only with none up does it dial by key | `OpenOutboundControl` over Amp `ResolveConnectedLink` |
| Relayed call, a direct link to the peer is Connected | The glare winner (offerer) migrates onto it (10 s backoff, `kLiveAutoMigrateBackoffMs`; never back onto the direct link the call left) | `MaybeAutoMigrate` |
| Relayed call, Live | The offerer punches for a direct link at +3 / +20 / +60 s, the circuit's relay as introducer; a landed punch is picked up by the row above. Armed at the connect, and started over on a network change (k5), a policy change (k6), and a live call's move onto a relayed link (a failover onto the relayed standby, a quiet rebind) | `CallDirectPath::ArmDirectUpgrade` → `PeerReachCoordinator::UpgradeToDirect` |
| TX-only (no frames arriving — a muted mic still sends silence frames) | Migrate onto a circuit under the live call; break-before-make escalation only if that fails | `EscalateTxOnlyViaCircuit` / `EscalateBreakBeforeMake` |
| Active link lost, or 1.5 s silent from a heartbeating peer | TX onto the standby at once; the peer follows its `active` heartbeat | `FailOverToStandby` |
| Active silent 3 s from a heartbeating peer, no standby | Lost (the row below): the peer's app died or its network went. The link under the path can stay Connected for most of a minute (its liveness window follows the keepalive cadence) | `ShouldEnterPathLost` |
| Active lost, no standby, peer still Connected on another link (dual-dial election after a simultaneous punch) | Quiet rebind: the offerer migrates there; nothing is reported unless it has not landed in 1 s (K011) | `EnterPathLost` |
| No path at all | `Reconnecting…` (the path Recovering `LinkLost`, `CallMediaStatus::Reconnecting`, timer runs on) for 30 s (`kLiveReconnectWindowMs`) while the offerer re-anchors (reach + migrate, the same reach request as the first connect: pair policy — a relay-only pair stays on relays — and the answerer's advertised relays, H013; retried every 2 s); then the call **dropped** (`LiveTransportErr::Dropped`, "Call dropped") | `CallDirectPath::Reanchor`, `ApplyReachPolicy`; its schedule live's `LivePairPath` on calls' `CallLivePolicy::Recovery(PairPath)` (live-sessions S4c) |
| The peer closes the active path without `bye` (it lost the path to silence; its `bye` lost) | A lost path, as the rows above — never the call's end; a closed media channel first waits 1.5 s for its control channel's `bye` / close (K014) | `DecideLiveActiveClose` |
| The peer hangs up | Its `bye` ends the leg at once (`on_remote_ended`); the call stays as it is until the peer's `call_leave` ends it (`RemoteEnded`) — or, none within **5 s** (`kPeerByeLeaveGrace`), the bye stands in for it (`ParticipantGone`). The bye stands for the peer's join it ended: the peer's leave or a join of its own (`CommitRemoteJoin`) within the grace settles it, so a member who left and rejoined is not ended by it. Never a failure, never `Reconnecting…` | `HandleBye`, `CallSessionWorkflow::NotePeerEndedCall` |
| This end hangs up (its call being left — the app's `StopCallMedia` marks it, ahead of the leave — or closed, then the media stops) | `bye` on the call's active path, then the channels close (`ILiveTransport::HangUp(call_id)`); a stop of a call still open and not being left (a failed connect, a restart) closes without `bye`. A call being left owns its ending: no path starts again, and its paths' reports and failures are not news (never `Reconnecting…`, never a failed call); its leave closes it as `LocalLeave`. Both name the call: the device's one transport serves its calls in turn, so a late stop of an ended call reaches no other call's leg | `CallDirectPath::StopMeshMedia` |
| The device's network changed (k5) | Amp probes every link and drops the dead ones within 2 s (so the rows above fire at once; [pp-cpp-amp KEEPALIVE.md § Network change](https://github.com/people-post/pp-cpp-amp/blob/main/docs/architecture/KEEPALIVE.md#network-change)); a reconnecting call re-anchors once links settled; a relayed call's upgrade punches start over; a re-anchor's miss while the links settle retries at its 2 s (the settle's 2.5 s is overtaken: pinned as it is, live-sessions S4c) | `CallDirectPath::OnLocalNetworkChanged` |

**Voice / video answer ([V051](../../projects/p2p-av-calls/DECISIONS.md#v051--voice-or-video-answer-video-calls-start-with-the-camera-on)).** `call_accept` may carry `video_allowed: false`, written only when the callee answers a video call as voice. A missing field means unchanged; the field never widens. The callee narrows its own session; the caller narrows the call only for a call started from a direct thread (no `origin_group_id`). Video calls turn the local camera on once media connects — held while the camera button would be hidden, and on the caller while the answer is only implicit (B30).

**An account with several devices.** A call invite is a control-lane account copy, so every device of the callee rings. The device that answers (or declines) tells its siblings with `call_answered_elsewhere` `{ call_id, accepted }` — a control-lane notice to its own account (`CallDeliveryPorts::notify_own_devices`); a sibling still ringing for that call stops (`LiveCallEndReason::AnsweredElsewhere`: no history there, nothing sent to the caller). Honoured only from our own account. Lab `a_call_rings_every_device_and_stops_once_answered`.

**Group calls: join, stay, end ([V053](../../projects/p2p-av-calls/DECISIONS.md#v053--group-calls-behave-like-teams--signal-join-while-it-lasts-stay-when-alone-removal-ends-your-part)).** A group call (`origin_group_id`, or more than two offered) lasts while anyone is in it: `TransitionOnLeave(…, group)` ends it only when nobody remains, and the last one in waits (`kAloneInGroupCallMs`, 2 min, counting down on its screen as "Waiting for others… m:ss", then leaves by itself and says so; the app asleep starts the wait over). A live group call on its 1:1 path (two in it) where nothing (audio or video, muted peers included: they send silent frames) arrives from anyone for 30 s is left too (`StepNoMediaWatch`; connecting, moving and reconnecting pause it); on the hop each participant is watched on their own instead ([§ Participant liveness](#participant-liveness-v067)), and the last other taken as gone leaves this device waiting alone. Whoever it was offered to and is not in it — declined, missed, left — sees it as joinable (`JoinableGroupCall`: someone else Joined, within 6 h); the call button on that group joins it (`StartCall` → `JoinCall`) and reads "Join" meanwhile (on phones the call bar's "Join" takes over while it shows, so the header button goes back to the phone icon). Two members calling the group at once keep the lower call id, as two people calling each other do (`CrossedCall` → `OurUnansweredGroupCall`). The joiner sends `call_join_request` to the participants; the earliest joiner still in answers with the mid-call invite, which the joiner accepts without ringing (sent non-urgent, so the relay sends no wake push and no system call screen appears; a retry at half of `kJoinRequestTimeoutMs` with `any` lets anyone answer; no answer means it ended). A roster listing someone who left as Joined brings them back only with a `joined_at` newer than theirs. Who drops out of the group drops out of its call: the group's roster store says who it took off (left, removed, dropped by a check) or that the group ended (`GroupRosterChange`), the hub hands that to the calls participant, and the calls loop takes them as left (`GroupMembersGone`: key rotation, also for one invited who never joined or already left, since every invite carries the key), leaving when this device is the one or the group ended ([V058](../../projects/p2p-av-calls/DECISIONS.md#v058--call-control-is-live-on-the-control-lane-group-calls-ride-the-groups-roster) 3); only members may ask to join (`ICallConversation::GroupMembers`). The last one's `call_ended` goes to everyone offered. Signaling to several (roster, attach, ended, join requests) goes out through the control lane's send to many (`CallControlClient::SendToEach`), sealed per pair off the calls loop. Invites go one by one on the calls loop, since an accept must find its invite recorded, and ring whoever can be invited: a start fails only when nobody could be (V058 2). Each media key rotation (V003) reaches the hop path's key ring ([§ Media key rotation](#media-key-rotation-v003-v068)). A `call_ended` from someone no longer in the call does not end it for a device still in it with others (`CallSessionLogic::CallEndedStands`, V067 8).

**Guests in a group's call ([V062](../../projects/p2p-av-calls/DECISIONS.md#v062--guests-in-a-groups-call-labelled-brought-by-members-removed-by-owner-and-admins)).** In a call with an `origin_group_id`, someone outside the group's roster is a guest; the group keeps order in its call as it does for invites. Calls read the group through a port of their own, `ICallConversation::StandingIn` → `CallGroupStanding` (which `calls_binding` answers from conversation's `SessionGroupStanding`: member; may bring a guest: `GroupAllows(BringSessionGuest, role, preset)`, any member in an Open group, the owner and admins in a Managed one; may remove a guest: owner and admins; may invite to the group), which the conversation reads from its roster store and preset (`lib/conversation/LiveSessionConversation`'s `GroupStandingOf`); none means this device holds no roster for the group — a guest's, or a member's that does not hold it yet (just joined; a restored device still checking), which the standing alone cannot tell apart: a guest's device knows it is one because its own participant row names who brought it (`brought_by`, as the guest invite left it). The decisions are pure (`lib/calls/CallGuests`):

| Rule | Detail |
|------|--------|
| Brought by | The mid-call invite of a non-member carries `guest: true` and `brought_by` (the inviter) — additive, both or neither; roster rows (`call_roster`, the invite's `participants`) carry them the same way, and the participant row keeps `brought_by` once known (`CallParticipant::brought_by`, the stores' `call_participants.brought_by`). The tile reads "Guest" (desktop cards and roster chips, phone tiles) and every participant is told once "{name} joined as {bringer}'s guest" (`CallNotice::GuestJoined`). Someone who joined the group since is no guest any more (`CallMembershipOf` reads the roster) |
| Who may bring one | `DecideCallAdd`: a member allowed to under the preset; inviting a member is an ordinary invite; a guest's device (no roster, its own row brought by someone) adds nobody — guests do not bring guests, and it hides Add people (`AddsPeopleToCall`), as does a device whose roster leaves its account out. A member's device without the roster yet adds people as ordinary invites, since an unknown roster never refuses a group's call; the devices that hold the roster check the entries. The bringer's device refuses the invite (and its picker leaves out non-members); no receiver drops an entry on membership ([MC002 5](../../projects/membership-convergence/DECISIONS.md)): one that does not check out against its copy of the group's list (`TakesCallRosterEntry`) is logged and kept, and the tile says what it is (`CallMembershipOf`: Member, Guest with its bringer, or Unverified while this device's copy may be behind). A guest's own device cannot check and takes the invite; it rings with "Joining shows you to the N people in this call." |
| Removal | `call_remove {call_id, identity, n}` (control lane; the gate takes it from someone in the call; `n`, the removal's number in the call's removed set, MC007: an older app's has none). The owner and admins send it, for a guest only, whether or not they ever joined ("Remove from call…", asks first): to everyone in the call or ringing, the guest too, then the guest's leave here. Every device checks it (`DecideCallRemove`): from the owner or an admin, naming a non-member, the guest is taken out (`GuestRemoved`): their row becomes `Removed` and the key rotates without them (V003), whether they were in the call, ringing, or declined, missed it or left (out of the call, yet holding the key their invite carried); a `Removed` row is refused the call's key ([§ Key gate](#key-gate)) until an invite afresh; naming this device's account on a guest's device (no roster to check by, its own row brought by someone), it leaves the call ("You were removed from the call"); another guest's device follows it for someone labelled a guest. A member's device without the roster yet, named, stays (members are never removed). Refused: naming a member (members leave a call by leaving the group, V053), from anyone else, or in a call with no group. A device that ignores it is cut off by the rotation; one that missed it learns it with the key ([§ Key gate](#key-gate), the removed set) |
| A guest stays a guest | No chat history, no member list, no group membership. With no roster for the group a guest's device has no Join and answers no join request; a member's device drops a join request from someone not in the group, so a guest who left cannot ask back in — a member in the call brings them back (a new guest invite). "Add {name} to the group" on a guest, for whoever may invite to the group (`GroupAllows(Invite, …)`: Open any member, Managed the owner and admins): the ordinary invite made in the call (`GroupMembershipWorkflow::InviteFromSession`: `context: "call"` and the call id, which the guest's `contacts_only` policy takes from someone it is in that call with) |
| No group | Unchanged: anyone adds anyone, nobody removes anyone |

The app probe's `call_remove` / `call_add_guest_to_group`, `state`'s `members` (`guest`, `brought_by`, `can_remove`, `can_add_to_group`; `membership` is the screen's, MC002 7), `ring_guest` / `ring_people` and `media_epoch`; app lab `group_call_guest`.

**Membership in a group's call ([MC002](../../projects/membership-convergence/DECISIONS.md#mc002--a-group-call-checks-the-callers-group-version-a-guest-check-never-drops-anyone)–[MC005](../../projects/membership-convergence/DECISIONS.md#mc005--the-calls-audio-and-its-screen-follow-the-same-set)).** Every device of a group's call must end up with the same people in it, hearing each other, even when its copy of the group's list or some of the call's messages lag ([membership-convergence](../../projects/membership-convergence/), the field case F1–F10):

| Rule | Detail |
|------|--------|
| The caller's copy of the list (MC002 1, 3) | A group call's invite, and a mid-call invite, to a member carries the caller's copy state (`group_copy`: `statement_epoch`, `changes_hash`; additive, released builds ignore it; a guest's gets none). The receiver hands it to the conversation (`ICallConversation::NoteCopy`): behind or ahead, the conversation's catch-up asks the caller (the group's own signed repair, one limiter for copies, changes and calls), and the roster request carries the asker's copy so the caller asks back when the asker holds more. Calls never reads statements or changes. An invite from a caller this device's copy does not list rings when the caller's copy is newer (this device is behind), and is ignored otherwise |
| Never a drop on membership (MC002 5–7) | An entry this device's copy does not list (a stale copy) stays in the call, in the invite and in every later roster (`TakesCallRosterEntry` logs it); the screen labels it (`CallMembershipOf`, nothing stored: a copy that catches up relabels at once): Member, Guest with its bringer (`brought_by`), or Unverified. Only the labels and who may remove whom wait on the list; the ring, the connect, the key and the media do not |
| One writer per fact (MC003) | A row moves to Joined on the person's own accept or join, on their own frames under the call's current key (live's `live_event::Heard` for an announced stream with no participant on it: a row neither Joined nor Left becomes Joined, and this device's roster goes out as after an accept), or on a roster entry with a newer `joined_at` (V053). To Left on their own leave, a signed removal (V062 3), or the key's coordinator's roster sent with its rotation — recognised by its sender (the coordinator as this device computes it) and its newer `media_epoch`, so an older build's coordinator is taken too. A decline only from its own account and never over Joined; Missed from this device's own ring; a roster's word on either only for a row not Joined. Forward only: a Left ends the join it names or an older one. Anything else a roster says about someone else's presence is ignored (logged once per call and sender); rosters keep flowing, they just cannot demote |
| A roster that lacks someone (MC003 6) | A roster whose sender does not list as Joined someone this device has Joined gets this device's roster back, to that sender alone, once per such gap: two devices that each missed the other's accept learn of each other from one who has both |
| "Can't hear" is local (MC004) | [§ Participant liveness](#participant-liveness-v067): only the key's coordinator makes gone everyone's |
| Heard follows the set (MC005) | Calls gives live its Joined others as the session's participants (`CallMedia::SetParticipants`) at each change; one taken out of the set loses their stream (at once when liveness has not watched them yet, else with the leave its next step reports). Tiles and audio read the same set |

Tests: the membership test bed (`call_membership_bed_test`, on `calls/testing/call_group_bed.h`: N devices with their call stacks and a switchboard that drops, holds and releases messages; seeded drops, a larger set labelled `membership-full`), the same bed over the records' own group (`call_records_group_test`), unit tests per rule, and comms' lab C16–C17 (a device that missed an add, a member or the one it missed calling: everyone hears everyone, the one it missed labelled Unverified there; C16 with either older).

**Where the answerer is reachable ([H013](https://github.com/people-post/pp-cpp-mesh/blob/main/projects/media-hop-reachability/DECISIONS.md#h013--the-callee-advertises-where-it-is-parked)).** `call_accept` carries `circuit_parked`: the relay PeerIds holding a circuit reservation for the answerer when it answers (at most 4, ids only), read from the mesh's published view. The caller's circuit tries them first, in that order, then its own ranking; a `not registered` miss is retried once only on an advertised relay. The answerer waits for the caller's circuit up to **60 s** from the start of its reach (`await_hold_ms`), since the caller starts only once the accept crossed its inbox; the wait ends sooner when a link comes up or when the caller's connect gives up and it sends `call_connect_give_up` `{call_id, identity}` (additive — old peers ignore it), so both screens leave "connecting" together.

**Mobility and pair policy (k6).** Each end classifies itself `stationary | mobile | unknown` (`MobilityClassifier`: cellular or metered attachment → mobile at once; three attachment / observed-address changes in 10 min → mobile; back to stationary after 5 min calm; K004) and advertises it as `caps.mobility` on `call_invite` / `call_accept` (no `caps.v` bump; missing → unknown, K005). A mid-call flip is sent as `call_caps_update` `{call_id, identity, caps}` (additive plumbing — old peers ignore it). Both ends compute the same `LivePathPolicy` from the two classes (`DecideCallPathPolicy`, K013):

| Pair | Call-start punch (answerer's Await) | Offerer's circuit at start | Upgrade punches | Relay | Standby priority |
|------|------|------|------|------|------|
| Stationary / Stationary | yes | after the direct dial's budget (12 s) | yes | standby | low (direct), medium (punched) |
| any Unknown, no Mobile | yes | after the direct dial's budget (12 s) | yes | standby | high |
| any Mobile | no — waits for the offerer's circuit | **beside the direct dial** (`race_circuit_at_start`, K015) | no | **anchor** (the call stays relayed) | high |

**The anchor pair races the circuit** ([K015](../../projects/call-path-resilience/DECISIONS.md#k015--a-call-whose-relay-is-the-anchor-races-the-circuit-beside-the-direct-dial-the-app-remembers-its-last-good-relays)). The offerer's reach sets `PeerReachRequest::race_circuit` when the policy says `race_circuit_at_start` (`CallDirectPath::ApplyReachPolicy`): the circuit starts with the direct dial and the first link to connect carries the call — a direct one that lands first still settles it Direct. Without it a peer the dial cannot reach cost the dial's 12 s budget (a 9 s handshake timeout, the pivot at 12 s) before the circuit even started. The re-anchor (k4) races too — it builds its reach with the same policy and the call is silent until it lands. A relay-only pair has no dial to race (`RelayOnlyPolicy` clears it); the relay standby and the TX-only escalation are `exclude_direct` circuits, nothing to race; Await ignores it. The mesh only races a dial to a public Preferred (pp-cpp-mesh PEER_REACH § 5). Logged on `Connect start … race_circuit=`, the re-anchor's `reconnect:` line and `path policy`. Where the circuit goes first after a start is the app's last good relays.

**Privacy narrows the policy:** a call whose peer may not learn our address (outside `mesh.direct_connections`) gets `RelayOnlyPolicy` from `CallStack::PathPolicyFor` — no direct dial, no punch, no k3 upgrade, the relay anchors — and its invite / accept carry no listen addresses.

Override (dogfood / lab): config `mesh.mobility` (`auto | stationary | mobile`) or `--mobility=`. Owner: `CallStack` (classifier + per-call remote classes, fed by `NetworkMonitor` and the hub's observed-address changes); consumers: `CallDirectPath` (upgrade, relay standby, reach `allow_punch` and `race_circuit`).

Product surface: `on_path_changed` → the path's `PathMigrated` (Live stays Live; the path label follows the bound link), `on_path_lost` → `Reconnecting` (unless the call is moving onto the hop: a peer's SoftMigrate release closes the 1:1 stream without `bye`), `on_remote_ended` → the peer's end (above). A leg that had connected and ends under the call — the reconnect window ran out, its link went — is reported (`on_failed`, `LiveTransportErr::Dropped`), and the connect-health tick never calls a call that was connected a connect timeout: a stream gone after connect with no report for 2 s (`kPairStreamGoneGraceMs`) is a dropped call too, so it is not left `InCall` with no media until the 75 s connect budget. Both take the dropped-call path, read from the code, never the message (`CallDirectPath::SurfaceDropped`): the path's `Dropped`, `direct_report::MediaFailed` of kind `CallMediaErrorKind::Dropped` (a 1:1 call ends on it, its end record a drop: S5e step 3), a media error of the same kind — never a connect failure. The app shows "Call dropped" (`call.status.disconnected`: its kept `Disconnected` page, a call that was live and failed); the kind keeps it from a second prompt, as `ConnectTimeout` does for the 75 s connect budget's "Couldn't reach them" page. Roles: the offerer is the glare winner and drives; a bundle born from the peer's hello takes the complementary role. Lab coverage: hard-w5 Phase-9 UPGRADE (relayed → direct → blackholed → relayed standby), Phase-10 PUNCH, Phase-11 FLIP (address change mid-call → failover onto the added relay standby) and Phase-12 MOBILE (a pinned mobile end keeps a punchable call on the relay) (a serving node's hard lab).

---

## Participant liveness ([V067](../../projects/p2p-av-calls/DECISIONS.md#v067--every-participant-sends-every-40-ms-each-device-watches-each-participant))

A participant whose app dies cannot send `call_leave`, and in the SFU topology the media path ends at the hop, which stays up. So the call watches each participant by their media:

- **The invariant:** every participant sends a sealed audio frame every 40 ms (silence included) from joining media until leaving — mute zeros the PCM, an OS audio interruption sends silence, a mic that gives nothing (refused, missing, starved, lost for good) is sent as silence, no Opus DTX; the camera does not matter (audio carries liveness). When the capture thread itself is held by device work (an open behind the OS mic prompt — up to the 20 s open budget —, a reopen, an audio rebuild, a route change), the engine's silence keeper sends silence in its place after 1 s (`kSilenceKeeperAfterMs`), on the same sequence and capture clock.
- **What counts as a sign of life:** a frame that opened under the call's key and advanced its sender's sequence (per stream, channel and sender `instance`: `PublisherFrameFreshness`) — the hop cannot forge a frame, and a repeat or an older seq says nothing. The group path's data plane (`LiveFrameChannel`) notes the time per publisher stream.
- **The rule** (`ParticipantLivenessWatch`, stepped every second by the session's relay path from its first live attach; each participant's state is `LiveParticipantState`: Admitted, Heard, Quiet, Gone, Left, LS009 machine 3): nothing from a participant for 3 s (`kParticipantQuietMs`) → their tile reads "Reconnecting…", dimmed, their last picture not shown as live (phone tiles, desktop cards, a sync icon on the roster chip); 30 s (`kParticipantGoneMs` = `kLiveReconnectWindowMs`, the 1:1 reconnect window) → gone (`hop_report::ParticipantLost` → `CallSessionWorkflow::NoteParticipantLost`): on the key's coordinator (below) taken as gone exactly as their leave would (`ParticipantGone`: out of the live call, the key rotates without them per V003, the roster says so, and the screen says "{name} lost connection"); on any other device kept, their tile reading "Can't hear {name}" (live's `LiveHearing::CantHear`, the session view's and the call screen's `hearing`). Frames coming back clear it, before the window or after it (a gone clock is heard again at their next fresh frame, and a later silence is a gone of its own). Someone not heard yet (still joining the hop) is not dimmed, and is taken as gone only after their attach wait and the window (75 s: their app died while joining). Someone gone who comes back rejoins through the normal join request.
- **Each device hears alone; the key's coordinator decides gone** ([MC004](../../projects/membership-convergence/DECISIONS.md#mc004--i-cant-hear-x-is-this-devices-only-the-keys-coordinator-removes-x), amending V067 3–4: one device can lose someone the others still hear, through its own relay or link). Each device watches from the same signal, and what it judges alone stays its own: nothing is sent as state. Only the coordinator of those who would remain (`CallSessionWorkflow::JoinedWithout`: the lowest identity among the joined without them, the one who rotates without them, so a lost coordinator is decided by the next in line) takes them as gone; its rotation cuts them off (they ask back in, V067 8) and its roster moves them to Left everywhere (MC003; *Membership in a group's call* above). A device whose roster it cannot read takes them as gone, as before. A roster that takes the hop's owner out re-checks who owns it (`CallHopPath::OnGroupOwnerMayHaveChanged`: the hand-over of LS009 change 5), as this device's own gone does. The last other going quiet leaves this device alone (it is then the coordinator of those who remain): the 2 min wait (V053). On a 1:1 path (S5e step 6) the same watch is stepped on the path's health tick, on the last frame the pair handed the engine (`LiveSession::StepPairLiveness`): a peer quiet for 3 s reads "Reconnecting…" and the call goes on; frames coming back clear it. Only quiet is taken from it there: a 1:1 peer's gone is the pair's own reconnect window, and `StepNoMediaWatch` still says when no media comes at all.
- **Cut off ourselves** (V067 8): our own network going looks, to the others, like us gone quiet — at 30 s they take us as gone and move the key on. This device tells its side from theirs by what reaches it: **everyone stopped at once** (two or more others, heard and not taken as gone, whose last frames came within 2 s of each other, `kParticipantsQuietTogetherMs`, and nothing since), or **frames that never open** (they keep coming through the hop and no key held opens them, for 5 s, `kShutOutMs`, after 3 s of nothing opening: the others seal with a key we lack; `LiveFrameChannel::LastUnopenedFrameMs`). Meanwhile the call reads "Reconnecting…" (`hop_report::Activity` + `Progress{Attaching}`), nobody is dimmed (a tile dims only once the others' last frames are more than 2 s apart) and nobody's clock decides. Once the others must have taken us as gone (everyone at once for the gone window, or shut out for 5 s) it asks back in while staying in the call (`hop_report::RejoinWanted` → `CallSessionWorkflow::RejoinCall`: the join request to everyone offered; the earliest joiner answers with the mid-call invite). That invite ends this device's part there — nothing sent: no `call_leave`, no `call_ended` — and is accepted without ringing, on the hop, roster and key the others hold now (`LiveCallEndReason::Rejoining`: no history line). Unanswered within 15 s: if nothing at all came back, they may really have gone together, so each is judged on their own (taken as gone; the wait alone, V053); shut out (their frames come) and unanswered twice, the device leaves and says so ("You were disconnected from the call"), the group's Join there. With one other in the call, everyone-at-once cannot be told from their own drop: the per-participant rule holds, and frames that never open ask back in once our network is back (the relay still forwards their stream). App lab: `group_member_cut_off_rejoins` (the link down: our hop link drops, we reattach, then frames that never open), `group_member_silently_cut_off_rejoins` (every packet lost, the link up: everyone at once).
- **Some open, as many do not:** when frames of at least as many of the others come and open under no key held as open, for the same two windows (about 8 s), this device may be behind the call's key. It asks to be let back in (at most twice, then none for a while), and says so for the call's line, "Reconnecting…" (`ParticipantLivenessWatch::Behind`, `CallHopPath::BehindKey`, `CallUiState::behind_key`). That is all: it goes on sending and hearing, nobody is dimmed or taken as gone for it, it never leaves for it, and the call's status, its media status and its recovery read as they did. It goes at the first step where more open again.
- **The owner who died with its relay** (S5e 6d): a member whose seat is lost and who has heard nothing from the owner for the gone window (`hop_path_event::SeatLostLong`, armed when the seat is lost for what is left of the window since the owner's last frame — a dead relay's transport is found lost only about 25 s after it died —, dropped when the seat comes back) cannot tell the owner's death from its own network. It probes first: it reaches the owner and one other member (`CallDevice::ReachPeer`, racing the relay circuit), within 15 s (`kOwnerProbeBudgetMs`: a device not reached by then counts as unreachable). The owner is taken as gone only when the owner is unreachable and the other is reachable; when nobody is reachable, it is our side, and nobody is taken as gone. A relay seat lost after the session went quiet (the cut-off a dead relay shows first) recovers as a seat loss. Traces: `hop_owner_died_with_its_relay`, and a probe that never answers (`AnOwnerWhoseProbeNeverAnswersIsTakenAsGoneAtTheProbesBudget`); the comms lab's C8 (about 50 s from the owner's death to the group on another relay).
- **Our side pauses it:** while our own media is not live — not attached, being moved, reattaching, the hop lost (`CallRecovery`) — or this device was asleep (two steps more than 5 s apart), every clock starts over and nobody is dimmed: our own drop removes nobody. Asleep for the whole gone window (suspended, not just the network) means the others took us as gone and moved the key on: this device leaves the call and says so ("You were away too long, so you left the call"); the group's Join takes it back.
- **A gone publisher's stream goes, however they left** (a leave too): `ParticipantGone` → `CallMedia::OnParticipantGone`, and the watch's next step for anyone no longer joined some other way (a roster from the key's coordinator, which can land before this device's own 30 s) → the hop path drops the stream (frames the hop still forwards are dropped) and the engine lets it go (`MediaEngine::ReleaseRemoteStream`: track, decoder, frames — no concealment for a stream nobody sends, and its slot is free). The relay is not told; a leaver sends nothing more, so it forwards nothing.
- **Whose video this device takes is the app's** ([L017](../../projects/media-client-layers/DECISIONS.md#l017--the-app-chooses-whose-video-is-decoded-the-platform-sets-the-ceiling)): per call, an ordered list of participants and a count (`CallUiBackend::SetVideoWish`, a `LiveVideoWish`). The call's live session takes the first of them, in order, whose roster row sends video (camera on, not paused; never self), at most `min(count, media::RemoteVideoCeiling())`, again whenever someone's camera, the roster or the wish changes; the view says whose is taken (`LiveParticipantView::video_taken`). The engine decodes only those streams' video (`SetWantedRemoteVideo`: any other's is dropped before decode, and a stream no longer taken loses its decoder at once). On the relay, a stream not taken has its video channel unsubscribed (audio and data stay); one newly taken is subscribed again and its publisher asked for a key frame (`call_video_refresh`). With no wish, the first streams to send are decoded, up to 4, and a freed slot goes to the next stream to send.

---

## Media key rotation ([V003](../../projects/p2p-av-calls/DECISIONS.md#v003--rotate-media-key-on-every-leave-overlapping-epochs), [V068](../../projects/p2p-av-calls/DECISIONS.md#v068--a-rotations-minter-seals-with-the-new-key-once-the-others-hold-it))

**Whose key counts ([MC008](../../projects/membership-convergence/DECISIONS.md#mc008--whose-word-moves-the-calls-key), `CallKeyAuthority`):** a key is taken with its sender's roster at the same epoch, from the lowest identity joined, whatever epoch the held one has once its issuer is out; a key held before never again. One that is due and has not come in 45 s: the next in line takes those before it as gone and mints.

On every leave (a `call_leave`, a removal, a roster, a participant taken as gone) the epoch coordinator among those still in (V002: the least identity) mints the next epoch's key, sends it to each of them after its roster (`CallMediaKey`, resent at 2, 6 and 15 s, and in a group call every 30 s from then on: no ack on the wire) with the roster, and moves the call's row to it (`MoveToKey`, `CallMediaKeyOrigin::Minted`); the others move theirs when it reaches them (`Taken`). A device taken off an account rotates it too, though nobody left: the call's key reached it (every invite and every rotation goes to each device the account's card lists), so once an account's newer card drops a device (`PeerCards::SetOnDevicesRemoved`, our own account included), each live or ringing call where that account has a row moves its key on among who is joined (`CallStack::OnAccountDevicesRemoved` → `OnAccountDevicesRemoved`), and the new key goes only to the devices the newer card lists. The device taken off does nothing (`ConversationsHub::SetOnAccountDevicesRemoved` skips it); the app hands the hub's callback to the calls stack. On the hop, each attach's `LiveKeyRing` holds the epochs:

- **Sealing:** a key taken from a peer (or the attach's first) seals at once. The minter keeps sealing with the old epoch until each remaining participant's stream has shown it holds the new one — a frame of theirs opened under it (`NoteOpened`) — at most 3 s (`kSealHoldMaxMs`). So nobody waits on the minter's media for a key still on its way to them; what is left is the skew between the others' copies (a frame or two).
- **Opening:** every epoch from the one sealed with on (the newest at once), and an older one for 3 s after this device stopped sealing with it (`kPreviousEpochGraceMs`), then never.
- **The window:** the removed participant can open the minter's media until the others hold the new key (its delivery time, at most 3 s), and each other member's until the key reaches that member; nothing after the rotation completes.
- Frames that no key held opens are counted (`LiveRelayHealth::unopened_frames`; the app probe's `rx_unopened_frames`; app lab `group_leave_keeps_audio`).

### Key gate

Every way the call's key leaves this device passes one gate, `CallSessionWorkflow::MayHoldCallKey` (set on `CallMediaKeyExchange::SetKeyGate`; none set, no key goes): each `CallMediaKey` (`Send` / `SendCurrent`: the answer to an accept, a rotation's fan-out, its resends) and each invite's key (`ForInvite`: our invite, or our invite answering a join request). Admission is the same question: `ApplyRemoteAccept` lets in only whom the gate lets hold the key. It allows, it does not deny: the call goes on, and the identity has a row that may still join (invited, ringing, joined, declined, missed, left; not `Removed`) — an invite afresh needs no row — and, in a group's call whose roster this device holds, is in the group now or is a guest (their row names who brought them, or our invite brings them as one). No roster held (a guest's own device) checks no membership.

- **Removal is not for good.** A guest the owner or an admin took out is `Removed` here (`GuestRemoved`). Nothing they send (accept, join request, decline) and no roster moves the row back (`WriteParticipant` and `ApplyCallRosterToStore` keep it); only an invite afresh from someone allowed to bring guests does (`RecordInviteSent`), and its lift, carried in the removed set below, does on every other device. Someone taken off the group is refused by membership, not by a mark: back in the group, they may join again.
- **On the wire** `Removed` goes as `left` in a roster (the app's released versions read it so), and a roster saying `removed` is read as `left`: no roster removes anyone.
- **Resends.** The remover sends `call_remove` again at the key's resend times (2, 6 and 15 s) while the guest stays removed; each resent key goes with the roster as it stands then.
- **The removed set rides with the key ([MC007](../../projects/membership-convergence/DECISIONS.md#mc007--a-guests-removal-travels-with-the-calls-key)).** Per identity a counter (`CallRemovedSet`): odd removed, even readmitted, 0 never. A removal moves an even count to the next odd one (`call_remove` carries it as `n`, so a copy applied again changes nothing; an older app's, without one, changes nothing for someone already out); an invite afresh of a removed guest moves it to the next even one (the lift). The whole set, `removals: [{identity, n}]`, goes in every `call_media_key` (`CallMediaKeyExchange::SetRemovalsSource`: each send and resend), every `call_roster` and every `call_invite`; a key's set is taken before the key. A receiver merges by the larger count, so absence lifts nothing. Each entry passes the one sender check a `call_remove` does (`TakesRemovalFrom`): with the group's roster here, from any member (a `call_remove` from the owner or an admin); with none, only about someone labelled a guest. Applied: a removed identity whose row is labelled a guest becomes `Removed` (as by `call_remove`: refused the key, the coordinator rotates when they held it; this device's own account leaves); anyone else's is held, never a drop (MC002 5), and applies if they later show as a guest; a lifted one's `Removed` row goes back to `left`. So a `Removed` row on a device that missed every `call_remove` cannot come back by a roster's join stamp. The key in use may predate a removal (the guest's own leave can rotate it first, or the key's coordinator missed the removal), and its resends stop for whoever already seals with it, so a set that grows goes with this device's roster to the key's coordinator, and from the coordinator to everyone in the call (`ShareGrownRemovedSet`). At most 32 identities per call; when full, an entry gives way unless its identity's row here is labelled a guest, so held entries cannot block a guest's removal. A count is taken only up to 2^20 + 1 (odd): at that bound the guest stays removed for the call and an invite afresh of them is not sent; a removal the set cannot take is not sent either. Rows keep the count (`CallParticipant::removal_n`, the larger of stored and written; the stores' `call_participants.removal_n`), and the set is rebuilt from them when a call is read again (a `Removed` row stored without one counts as 1: an app store without the column is right for a first removal only). The remover is not proven: a member's modified app can put a guest out (an invite afresh brings them back); an older app as the key's coordinator sends keys without the set.
- **The direct pair's doorway.** A pair hello is taken only from a peer the gate lets hold the key (`LiveInboundPorts::may_take`: the account behind the dialer's PeerId; an unmapped one is left to the epoch), and only under the call's current epoch, or the one before for `LiveKeyRing::kPreviousEpochGraceMs` after moving on (`CallSessionWorkflow::TakesHelloEpoch`).

## Topology rules (V021 + V026 + V038)

| Joined N | Media path (target) | Notes |
|----------|---------------------|-------|
| 1 (ringing / solo) | No media yet | Invite outstanding |
| **2** | **Direct Amp call-media** when dialable; else **punch → circuit** nested Session | [V038](../../projects/p2p-av-calls/DECISIONS.md#v038--n2-circuit-for-nat-softmigrate-reserved-for-n3) — never SoftMigrate for NAT |
| **≥3** | **SFU** via `media_relay` hop | Soft-migrate same `call_id`; the owner picks the hop ([§ Group call hop](#group-call-hop--the-rule-now)); circuit may still reach the hop |

- Soft-migrate on 2→3: keep session/roster/key epoch; tear down 1:1 call-media after SFU attach.
- **Monotonic group topology ([V050](../../projects/p2p-av-calls/DECISIONS.md#v050--group-call-topology-11-first-planned-hop-monotonic)):** the pick arms a path on the **joined** count on every side (ringing never arms the hop); the first accept is direct 1:1, the third join migrates onto the **planned hop** chosen at StartCall from the invite list (one adjustment if an accept reported it unreachable); later joins re-pick only when the hop is full or unreachable for the newcomer, and a joiner whose accept arrives after the hop was announced is told it again — by the hop itself when it is a member's device, else by the call's owner (the earliest-joined participant; one sender, `RefanOutHopForJoiner`) — or it would wait out the attach wait and leave (`no_media_relay_hop`); nobody leaving triggers re-evaluation (N→2 stays on the hop). The earliest-joined remaining participant owns re-picks after the initiator leaves.
- Mid-call guest without a hop: refuse or eject — do **not** leave invitee on Connecting while existing peers stay on direct media.
- Auto `media_relay` attach is **group-only**; 1:1 undialable recovery is Amp dial / punch / circuit (V025/V038).
- **Hop dial:** SoftMigrate needs stack dialability — [media-hop-reachability](https://github.com/people-post/pp-cpp-mesh/tree/main/projects/media-hop-reachability) (Amp mesh, H001/H007; punch H009).
- **`MediaEngine::StartDuplex`:** starts capture + duplex send fn for **both** 1:1 Amp and hop SFU — not “join SFU” alone (document-only name; V038).

`LiveTopology` (`ShouldUseMediaRelay` = N≥3 only) matches V038.

---

## Lifecycle sequences

Module timing across the two planes. Product invite/roster rules stay in [DESIGN.md](../../projects/p2p-av-calls/DESIGN.md). Race mitigations summarized again under [Critical races](#critical-races-keep-documented-next-to-code).

### 1:1 happy path (N=2)

```mermaid
sequenceDiagram
  participant UI as CallController
  participant CSM as CallSessionManager
  participant L2P as CallDirectPath
  participant Eng as MediaEngine
  participant DM as CallMediaDirectService

  UI->>CSM: StartCall / AcceptInvite
  CSM->>DM: call_invite / call_accept (E2E control)
  CSM->>L2P: ScheduleStart as offerer or answerer
  Note over L2P: Post to UI thread so Accept click does not block
  L2P->>DM: Connect / hello / ack (libp2p stream)
  L2P->>Eng: StartDuplex (capture + Opus encode)
  DM-->>L2P: inbound Opus frames (AEAD)
  L2P->>Eng: OnInboundPacket
  L2P-->>UI: connected (LiveCalls) / chrome refresh
```

### Media-key defer (answerer before key)

The answerer holds the call's key from the invite (S5e step 2): it goes from `JoinedLocal` to `MediaConnecting` at once.

### Soft-migrate 2→3 (V025)

```mermaid
sequenceDiagram
  participant UI as CallController
  participant CSM as CallSessionManager
  participant L2P as CallDirectPath
  participant Topo as CallHopPath
  participant Eng as MediaEngine
  participant DM as Direct_DM
  participant SFU as MediaRelayService

  Note over UI,SFU: Soft-migrate when joined goes 2 to 3
  UI->>CSM: Accept / inbound CallAccept
  CSM->>Topo: OnRemoteAcceptJoined or OnLocalAcceptJoined n=3
  Topo->>Topo: Rank hops quote
  Topo->>SFU: AttachLocal
  Topo->>Eng: StartDuplex
  Topo->>DM: FanOut call_sfu_attach
  DM-->>CSM: peers CallSfuAttach
  CSM->>Topo: OnInboundSfuAttach
  L2P->>L2P: ReleaseDirectTransport at the seat's commit (keep engine capture; the link stays for control)

  Note over L2P,Topo: 1:1 connect fail — the call ends (LS009 change 1)
  L2P-->>CSM: MediaFailed (kind, hints)
  CSM->>CSM: end record, then Leave (MediaUnavailable) as the next event
```

**The move keeps its 1:1 link for control.** The picker's 1:1 media goes when its seat on the
hop commits (S5e step 7: the session's path is on the relay, and one media path runs). The
link to the 1:1 peer stays until the call's media stops (`CallDirectPath::control_peer_`), and call control to a peer with a live link goes over it at once as
well as by the relay (`ControlAlsoGoesDirect`): the peer gets `call_sfu_attach` in milliseconds
rather than whenever its inbox delivers (seen at ~30 s). The receiving control lane applies the
first copy and drops the other.

---

## Layer ownership

Respect the layer order `app → gui → feature → domain → lib → foundation → common`. Object lifetimes are parent-only destroy (UI affinity for SDL / ringtone teardown).

### Every class a call touches (as built)

Measured after live-sessions S5c (2026-12-04; S5b's names and folds, then S5c's session and participants, LS007); S5e's machines are measured in [§ State machines a call runs](#state-machines-a-call-runs-as-built). Lines are `.h` + `.cpp`. The thread is the calls owner (`kMediaSessionsOwner`,
`pp-media-sess`) unless the row says otherwise. "Per peer" is the state the class keeps about each remote participant.
The target cuts what the product and the UI touch down to one session and its participants
([live-sessions LS007](../../projects/live-sessions/DECISIONS.md#ls007--session-and-participants-the-only-things-a-product-and-its-ui-see),
[DESIGN § Target](../../projects/live-sessions/DESIGN.md#target)); S5c built the session's side (its participants, its
paths, its view) and left calls' two path classes and their driver interfaces in place (see § Against the component
rule).

| Layer | Classes | Per-peer state in |
|-------|--------:|-------------------|
| UI and presenter (the app's GUI, presenters, renderer and composition) | 24 | 7 (tile state; none hashes a stream id) |
| Calls' product workflow (`feature/calls`, the stores) | 13 | 5 (calls' own records) |
| Calls' paths and policy (`feature/calls`) | 14 | 3 (calls' decisions) |
| Live: session, participants, paths (`capabilities/live`) | 23 | 7 |
| Media engine (`capabilities/media`) | 4 | 1 (the engine, keyed by stream) |
| Transport, mesh and relay | 4 | 1 (the pair bundle) |
| **Total** | **82** (81 before S5c) | **24** (29 before S5c); one object stands for each remote person: `LiveParticipant` |

S5c added three classes (`LiveParticipant`, its table `LiveParticipants`, `LiveSessionView`) and removed two (the
path drivers `CallDirectDriver`, `CallHopDriver`): 82, one more than before, not fewer. Five places stopped holding
per-peer state: the liveness watch (who is quiet: now each participant's clock), `CallReachSignals` and
`LivePathMobility`'s one-per-call class (now addressed by participant), `LiveRelayPath` (it reads the session's
participants instead of re-reading and hashing the roster), and `CallUiState` (it carries a published copy of the
session's view, not a list of its own). The 24 left are, by kind (§ Where each peer's state lives):
- **The participant** (`LiveSession`'s `LiveParticipant`): id, role, stream id, sender state, V067 clock and quiet.
- **Data-thread state keyed by stream** (rule 2: data threads write only their own counters and read published
  views, never a participant): `LiveFrameChannel`'s wanted streams and freshness, `LiveKeyRing`'s hold, the engine's
  per-stream decode (PHASES S5 "Later"), the pair bundle's receive sequence.
- **Calls' own records** (its decisions, LS007: the product keeps its roster): the rows, `LiveCall`'s peers, the
  workflow's pending byes, `CallDevice`'s caps and PeerId → account, `CallStack`'s parked relays (H013),
  `LiveHopPlanning`'s accept reports, `CallHopPath`'s re-picked hop per guest, `CallDirectPath`'s pair peer.
- **Before a person is in a session:** `LiveDoorway`'s parked hellos, and `LivePathMobility`'s class per participant
  (caps arrive with the invite, before the call's session admits anyone: moving it into the participant lost the
  inviter's class, so it stays).
- **The UI's tile state** (DESIGN: the UI keeps its own): names, speaking, spotlight, textures, the roster rows.

About 30 pure units in `lib/calls` and `lib/live` (the path's step, codecs, logic) hold no state and are not counted.

**UI and presenter** (UI thread): the app's, counted above.

**Calls' product workflow**

| Class | Lines | Job | Per peer |
|-------|------:|-----|----------|
| `CallUiBackend` | 553 | The UI's façade (UI thread): intents posted to the owner; `Media()` is the engine as `IMediaView` | none |
| `CallUiState` | 78 | The snapshot the stack publishes after each step | none of its own: a published copy of the shown call's `LiveSessionView` |
| `CallReads` | 232 | Read-only store queries for the screen (any thread) | reads the rows |
| `CallStack` | 1189 | The runner: the loop, the stores, the engine and its adapter, the device, the session manager, the media plane, mobility; publishes `CallUiState` | the relays a peer parked (H013) |
| `CallsLoop` | 193 | The owner's queue and wakes | none |
| `CallDevice` | 1391 | Owns and wires the parts, routes their events; borrows the seat and doorway from the lent `LiveDevice` | relay caps by mesh PeerId, PeerId → account |
| `CallSessionManager` | 811 | UI intents and the inbound control table | none |
| `CallSessionWorkflow` | 3238 | The only writer of the rows and of `LiveCalls`; after each participant row it writes, tells the call's media who is in (`SetParticipants`: admit, remove, sender state) | through the rows; a peer's pending bye, the answerer kick's peer, a roster's leavers |
| `LiveCall`, `LiveCalls` | 887 | Each call's facts, admission to close | the call's peers (identities) |
| `CallControlClient`, `CallMediaKeyExchange`, `CallInitiationBilling` | 263, 229, 154 | Control out; keys minted, rotated and sent (per call, V003 / V068); billing | none in memory |
| `ICallSessionStore` / `ICallSessionReader` | 69 | The stored rows | `CallParticipant`: state, `media` {muted, video, on hold, paused}, brought by (V062), joined and left at |

**Calls' paths and policy**

| Class | Lines | Job | Per peer |
|-------|------:|-----|----------|
| `LiveCallMedia` | 195 | Call id → its `CallMedia` | none |
| `CallMedia` | 605 | One per admission: holds the `LiveSession` (lends it the device's claim, gives it its outbox and routes its events to the group path) and calls' two paths; decides the path (V050) and calls the session's hand-off; tells the session who is in; mute, camera and keyframes go through it | none (the session holds the people) |
| `CallDirectPath` | 2406 | The 1:1 path: its steps of the session's path, the connect request (through the session: `ConnectPair`), the failure decision, the S4c acts, Retry, the key resend; opens the session's `LivePairPath` on its transport and reach | the pair's peer, its reach kind, a deferred inbound peer (calls' record) |
| `CallHopPath` | 2791 | The group path: who picks (V054), the planned hop (V050), guests and refusal (V029 / V062), ejection, N ≥ 3, its attach report (`InboundAttachGate`), the group's relay (owner and version), the 6d probe; opens the session's relay path (with its seat and frame channel) on calls' seal context, relay and signals, and commands the seat through the session (`TakeSeat`, `LeaveSeat`, `StopRelayPath`) | guest → re-picked hop (calls' decision) |
| `LiveHopService`, `LiveHopRelayDeps`, `LiveHopRanking`, `LiveHopPlanning` | 77, 105, 269, 327 | The device's relay deps, hop ranking and V050 planning | each joiner's accept report, per call |
| `CallLivePolicy`, `CallLiveSignals` | 166, 82 | Calls' answers to `ILivePolicy`; live's signals on the `call_*` wire | none (fans out to the joined roster) |
| `CallReachSignals` | 345 | Punches, R1 and caps updates to the active call's pair participant (the one other participant of its session) | none (it asks who the pair is with) |
| `CallNodePorts` | 50 | What calls asks of this node and tells it; the paths' deps, the mesh's hooks and our addresses are live's `LiveMeshNetwork`'s since calls-through-live C2, the pair transport `LiveHost`'s | none |
| `LiveMeshNetwork` (live) | 480 | Live on this node's mesh: the paths' deps, the connectivity's two hooks for every product, the disclosure answer, our addresses, the network change | its users |

**Live: session, legs, managers**

| Class | Lines | Job | Per peer |
|-------|------:|-----|----------|
| `LiveDevice`, `LiveDoorway`, `LiveMediaClaim` | 118, 316, 348 | One per device: the doorway parks inbound pair hellos until their key; the seat lets one session have media | parked hellos by session |
| `LiveSession` | 395 | The engine handle and its start under the device's claim, the key ring, its participants (their one writer) and their liveness watch, its relay path (seat, frame channel) and pair path and their commands (`TakeSeat`, `MoveSeat`, `LeaveSeat`, `StopRelayPath`, `ConnectPair`), the Pair → Relay hand-off's check, its outbox and its view; mute and camera | its participants |
| `LiveParticipant`, `LiveParticipants`, `LiveSessionView` | 218, 62 | One remote participant (id, role, stream id computed once, sender state, V067 clock and quiet) and the session's table of them; the view the UI reads in its product's snapshot | each participant |
| `LiveEngineHandle` | 126 | The session's gate onto the engine | none (passes on a stream's release) |
| `LiveKeyRing` | 166 | Epoch keys and V068's hold (own lock, any thread) | the streams that have not yet shown the new key |
| `ParticipantLivenessWatch` | 448 | V067's checks of the session as a whole (live since, cut off, rejoin asks); returns each participant's clock stepped (the session writes it back) | none |
| `LiveFrameChannel`, `LivePathView` | 354, 32 | Seal, open and filter relay frames; the frame sink runs on relay I/O, the send function on the engine's capture threads, both reading the view | by stream: wanted, freshness (stream, channel, instance → seq), last fresh, keyframe asked |
| `LiveSendPort`, `LiveRelaySeat` | 77, 201 | A closable send; the seat's attach, subscriptions and loss watch (the session's since S5c) | none |
| `LiveRelayPath` | 1269 | The relay path (S5b folded the relay leg and its path manager): the seat's streams, keyframe asks, dropping a participant, adaptation, the liveness step, the key install, taking, moving, leaving and keeping the seat; relay moves, attach wait, reattach and announce | none (reads the session's participants, reports to the session) |
| `LivePairPath`, `LiveConnectDiag`, `LiveInboundReply` | 935, 429, 47 | The pair path (S5b folded the pair leg, its path manager and the key wait): one Amp bundle to one participant (its receive on the io lane), its upgrade, standby and re-anchor, the wait for the session's key; diagnostics; a hello's answer | the one peer; whom the key wait is for |
| `LivePathMobility`, `LiveHealth` | 132, 535 | Each participant's mobility class; quality grading | mobility by session and participant; relay health by relay PeerId |

**Media engine**

| Class | Lines | Job | Per peer |
|-------|------:|-----|----------|
| `IMediaSessionEngine`, `MediaEngineAdapter` | 70, 137 | The neutral port live drives; the app's adapter | none |
| `MediaEngine` | 3731 | Capture, encode, decode, playout (threads `pp.capture`, `pp.playout`, `pp.video`, `pp.keeper`, a decode executor, one worker per codec) | by stream id, made on its first packet: Opus decoder and jitter buffer (at most 8), video decoder (the streams the app's wish takes, at most the platform's ceiling, `RemoteVideoCeiling`: 8 native desktop, 4 iOS/Android; no wish: the first 4 to send) with its restarts, arrival stats, the last frame and its time, keyframe asks, health (frames, last heard, peak level). No gain per stream |
| `IMediaView` | 144 | The screen's view: frames by stream, levels, health, local knobs | none |

**Transport, mesh and relay**

| Class | Lines | Job | Per peer |
|-------|------:|-----|----------|
| `LivePathsTransport`, `LivePairLegs` | 357, 1547 | The pair's session on the live paths: hello, glare, busy, bye, frame crypto, the connect deadline (own lock, after the lane's); the paths' failover is `LivePaths`' | a leg per session, with its remote PeerId and path set |
| `PeerReachCoordinator`, the `media_relay` client (`AttachToMediaRelayAsync`) | pp-cpp-mesh | Reach a peer or a relay; the relay session | none |

### Where each peer's state lives

| What about a remote participant | Where today | Keyed by | Written by (thread) |
|---|---|---|---|
| In the call: state, joined / left at, a guest and who brought them | the stored row; a copy in `LiveCall::peers_` | identity | the session workflow (owner) |
| Their mute, camera, on hold, camera paused (V060) | the same row's `media`, from their `CallRoster` fan-out; the workflow hands it to their `LiveParticipant` (`LiveSenderState`) | identity | the session workflow (owner); the screen reads it from the session's view in `CallUiState` |
| Their stream id | their `LiveParticipant`, computed once when admitted; calls ask the session (`StreamIdOf`), the screen reads the view | identity | the session (owner) |
| Which streams we take | `LiveFrameChannel`'s wanted set and its published view | stream id | the owner; read on relay I/O |
| Fresh frames (V067 2) | `LiveFrameChannel`'s freshness and last-fresh times | stream id | relay I/O |
| Quiet and gone (V067) | each `LiveParticipant`'s clock (watched since, gone, quiet); the view in `CallUiState` | identity | the session (owner), from the steps `LiveRelayPath` runs through the watch |
| Holds the new key (V068) | `LiveKeyRing`'s hold | stream id | data threads, under its lock |
| Decode, jitter, last frame, level | `MediaEngine` | stream id | the engine's threads |
| Speaking, spotlight, tile, name, avatar | `CallActiveSpeaker`, `CallController`, `CallVideoTileRenderer`, `CallRosterCache` | stream id or identity | UI |
| Stats | engine health by stream; relay health by relay PeerId; nothing by participant | — | — |
| Hop planning, relay caps, account | `LiveHopPlanning`'s accept reports; `CallDevice`'s caps and account books | identity, mesh PeerId | the owner |
| The 1:1 link | the session's `LivePairPath` (opened by `CallDirectPath`), the leg coordinator's bundle; `CallReachSignals` and `LivePathMobility` address the pair's participant | identity, PeerId, session | the owner; the io lane |
| Volume, mute for me | nowhere | — | — |

One person still has three keys — an identity (calls' rows, the participant, signals), a stream id (the channel, the
engine and the tiles) and a mesh PeerId (the pair leg, caps, relay health) — but the stream id is now computed once,
by the participant. A join or a leave is written to the rows, and the workflow tells the call's session in the same
step (`Admit` / `Remove`); the relay path, the channel, the liveness step and the engine follow from the session. The
screen reads each person from two sources: the rows (who, guests) and the session's view in its snapshot, plus
`IMediaView` for frames by the view's stream id.

### Against the component rule

Today's classes measured against the component rule (1–5: one state, one thread, one reason to change, a narrow
surface, testable alone). The target's cards are
[live-sessions DESIGN § Components](../../projects/live-sessions/DESIGN.md#components).

| Where | Breaks | How |
|---|---|---|
| `CallHopPath` (2806), `CallDirectPath` (2404) | 3, 4 | Still each changes for several reasons: what is left of path mechanics (the attach's commit checks, the connect request), driving recovery through the session's paths (`path_.` / `pair_.` calls: the session holds the paths since S5c, but these classes still sequence them), signalling (the inbound attach's coalescing, the key resend) and calls' decisions (V054, V050, V062, Retry) |
| Calls sequencing live's paths | 3, 4 | The drivers went, and the seat's leave, move and stop are session commands; but `CallHopPath` still drives the relay path's flight, attach wait and recovery step by step (about 150 calls into `path_`), and `CallDirectPath` the pair path's upgrade, standby, re-anchor and key wait (about 60 into `pair_`). Moving that sequencing into the paths, behind policy ports, is the work left: [live-sessions LS008](../../projects/live-sessions/DECISIONS.md#ls008--a-path-runs-its-own-sequence-products-command-and-answer) (accepted 2026-12-04) and [S5d](../../projects/live-sessions/PHASES.md#s5d--the-paths-run-their-own-sequence-ls008); every use mapped in [DESIGN § Paths run their own sequence](../../projects/live-sessions/DESIGN.md#paths-run-their-own-sequence-ls008) |
| A remote participant's state | 1 (mostly mended) | One `LiveParticipant` per person: stream id, sender state, V067 clock. Left split: their rows (the product's, by design), the frame channel's freshness by stream (data threads), the engine's per-stream decode (PHASES S5 "Later") and the UI's tile state |
| `CallMedia` with `LiveSession` | 1 (mended) | The engine's start under the claim, the hand-off's check, the outbox and the people are the session's; `CallMedia` keeps the call's decisions (V050) and the call → session map |
| `LiveRelayPath` (1269) | 3 | Still five reasons to change: keeping the seat, the streams, the liveness step, the key install, adaptation. Not split: the liveness step and the key install would go to the session (whose state they write) once it has a timer outbox of its own and knows this device without the path's port; adaptation alone would add a class for 40 lines. LS008 (accepted 2026-12-04) settles it: the path becomes the sequencer only, its seated work goes to `LiveRelayStreams`, `LiveKeyInstall` and `LiveSendAdaptation`, and the liveness step goes to the session ([live-sessions DESIGN § Paths run their own sequence](../../projects/live-sessions/DESIGN.md#paths-run-their-own-sequence-ls008)) |
| `CallReachSignals`, `LivePathMobility` | — (mended) | Addressed by participant: the pair's participant for signals, a class per participant per session |
| The call screen (`CallPresenter`, `CallController`) | — (mended) | Each person from the rows and the session's view in one snapshot; stream ids from the view |
| The participants | — (mended) | One writer, the session: the relay path and the watch read them and report (`ILiveParticipantsOwner`); the watch returns stepped clocks |
| Passes | — | `LiveSession`, `LiveParticipant`, `LiveFrameChannel`, `LiveKeyRing`, `LivePairPath`, `CallSessionWorkflow` (the rows' one writer), `MediaEngine` (large, but one state on its own threads) |

### Concerns and their rules

| Concern | Layer | Today | Target |
|---------|-------|-------|--------|
| Session rows, invites, participants | `lib/calls` | `ICallSessionStore` (written only by the session workflow) over `ICallSessionReader` (what every other part holds), `CallTypes`, `CallSessionLogic`; what a call's rows say and a peer's roster applied to them in **`CallSessionQueries`** (`call_queries::*`, `ApplyCallRosterToStore`) | Unchanged |
| Control encode/decode | `lib/calls` | `CallControlCodec` | Unchanged |
| 1:1 media legs on the mesh | live's `transport/` + `lib/live` | `LivePathsTransport`, `LivePairLegs` (the call's session and frame crypto on the live paths; the paths and their failover are `LivePaths`'); the leg's vocabulary and pure decisions (`LivePairSessionTypes`, `LivePairSessionLogic`, `LiveBundleLogic`) and its control channel's messages (`LiveControlCodec`) | Moved from calls: the live session calls and broadcast share |
| PC / Opus / H264 / SDL | `lib/media` | `MediaEngine` | libp2p/SFU packet transport only |
| Adaptation policy | `lib/live` (live) | `LiveAdaptation`, `LiveTopology` (the engine applies `MediaTargets`) | Moved from `lib/media`, then to live |
| Call stack ownership (phase assembly) | `feature/calls` | **`CallStack`** on live's **`LiveMeshNetwork`** | Stack owns stores / the device (`CallDevice`) and the session manager over it / the read side (`CallReads`) and starts and stops live's pair transport (`LiveHost`); the binding builds the 1:1 path's deps and the topology's relay deps (the device owns the seat; each call's `CallMedia` its paths) ([V040](../../projects/p2p-av-calls/DECISIONS.md#v040--callmediaplane--callstack-ownership-collapse)); dial registry / circuit reach / parking are the hub's shared `MeshConnectivity` and the media_relay client its `MeshMediaRelay`, both borrowed by the binding ([L015](../../projects/media-client-layers/DECISIONS.md#l015--a-neutral-meshmediaplane-in-libmesh-owned-by-the-product-hub-lent-to-calls-and-broadcast)); the app's calls participant owns the stack and drives it from the hub's lifecycle; `CallUiBackend` binds the stack |
| **Exclusive media bind (epoch)** | `lib/live` (live) | **`LiveMediaClaim`**, driven per call by **`CallMedia`** ([V036](../../projects/p2p-av-calls/DECISIONS.md#v036--mediaseat--exclusive-media-epoch)) | Sole `Acquire`/`Release`/`NoteStart`/`IsBound`; path ops token-gated (`AllowsPathOp`); SoftMigrate = path replace under same token. A lock only: no media state, no path |
| Session lifecycle + inbound dispatch | `feature/calls` | **`CallSessionManager`** | Signaling only for duplex start/stop (seat + path façades); mute/camera stay device controls |
| 1:1 phase / ring / listen desire | `lib/calls` | **`LiveCalls`** projection (each call's `CallMedia` in `feature/calls` **`LiveCallMedia`**); intents on **`CallSessionManager::Apply`** | Phase projected from the calls; see [Ringing handling](#ringing-handling) |
| 1:1 Amp dial + connect-fail | `feature/calls` | **`CallDirectPath`** (the call's `CallDirectDriver`; the connect sequence is live's `LivePairPath`, held by the call's `LiveSession` since live-sessions S5c) | Direct path under seat token |
| Soft-migrate / attach-wait / hop pick | `feature/calls` | **`CallHopPath`** (hop side of the call's coordinator; the migrate flight, attach wait and reattach loop are live's `LiveRelayPath`) | Hop path under seat token |
| N→path pick (pure) | `lib/live` (live) | **`LivePlannerSelectLogic`** | Joined N (V050); arm Hop vs Direct; relay-cap SoftMigrate nudge gates |
| The session's path (LS009 machine 2) | `lib/live` (live) | **`LiveSessionPath`** (`DecidePathStep`, pure) held by the call's **`LiveSession`** | Idle / Connecting / Live / Recovering (why) / Stopped; the transport and the relay take; the path's epoch |
| The 1:1 path's steps | `feature/calls` | **`CallDirectPath`** over live's **`LivePairPath`** | Connect / TX-only / Release; health timer; the 1:1 peer's liveness (S5e step 6) |
| The group path's steps | `feature/calls` | **`CallHopPath`** over live's **`LiveRelayPath`** | Takes (one in flight, one next), attach wait, inbound SFU; the group's relay; attach-wait timer |
| Media keys wrap/unwrap | `lib/calls` | `ICallMediaKeyStore` | Unchanged |
| Media keys between peers | `lib/calls` | **`CallMediaKeyExchange`** (owned by `CallDevice`, which fills its `Transport` from `CallControlClient`) | Mint (new call / rotation), wrap into the invite, send `CallMediaKey` (accept, resend, rotation), take a peer's wrapped key → "key ready" (V015 answerer start); the workflow decides when and moves the call's row to the epoch (`HandleInboundMediaKey`: forward only, `StepFor`) — the exchange never writes the row |
| Call media health | live's `common/live` + media's `lib/media` + `gui` | `LiveHealth`, `MediaEngine::HealthSnapshot`, hop `HealthSnapshot`, `CallController::ApplyMediaHealth` / `ShowCallDetails` | Tier A quality bars always (the engine's buffer pressure grades Poor only after 1 s at that level and is held at its last grade for 3 s after a local audio route change — the speaker toggle, or a device that came or went; a change inside a window does not extend it and the next window opens 10 s after the last ended; a pause in evaluation or a new call starts the 1 s over: `LiveBufferPressureGate`; the hop's pressure and missing audio grade at once; **`NoMic`** (appended after `NoAudio` so the numbers of the older levels keep their meaning) once the engine has said for 3 s that a microphone is wanted and no capture device is open — `MediaEngineHealth::mic_missing_ms`, read by `HealthSnapshot` as a look only: the session captures, the engine runs, the user has not muted, and the engine holds no microphone lease with a device (`mic_lease` absent or without a device); none of these explain the silence — OS microphone permission denied or not yet answered, the OS holding the audio session (a phone call, Siri), a route change queued or running; the clock starts over whenever one of them holds. While the engine is itself opening or re-opening audio (the first open, a default-device or route change, the end of an interruption: the capture thread's `OpenDevices` stage, `audio_reopening`, `audio_reopen_requested`) the time is not reported for up to 10 s, so a slow open is not a fault but a hung one is. Reconnecting still comes first, then the existing no-audio and one-way-audio grades exactly as before; `NoMic` is the page grade only where none of those applies, and the signal bars, tone and the quality ok/warn/error flags always follow the network grade alone (`LiveHealthView::network_quality`) — a closed microphone is not a bad line. The microphone fact itself (`LiveHealthView::mic_not_open`) is separate from the grade. On phones only (`AudioSession::MicNotOpenHintApplies`: iOS and Android, where the permission state is real) the status line says "Microphone isn't on" (`call.quality.no_mic`, short) in place of the timer — unless an audio-fault line (no audio, one-way audio), a hold, a reconnect or a stuck playout already speaks, which then wins — while, whatever the grade is, a bottom pill says "They may not hear you. Hang up, close PP completely, reopen it and call again." (`call.quality.hint.mic_not_open`), the pill at most every 30 s, group calls too; both go the moment the microphone opens by itself: the pill is withdrawn on the frame where the fact clears (hold, quiet frames and the grade do not matter; `CallNotice::Kind::HintWithdrawn` takes down only the pill with that text, nothing is withdrawn if another pill has taken its place, and the 30 s memory stays). On desktop a missing or OS-blocked microphone looks the same from here and restart-PP would be wrong advice, so the page there is unchanged; the metrics still count it (`no_mic_s`, `mic`). Nothing is retried or reopened because of any of this: a repair waits for real device logs); Call details for everyone, with a **Network** line when the call's link is known — smoothed round trip and Reliable resend % between 2 s samples (`LiveLinkHealthBetween`) of the association the call rides: the 1:1 call-media link (`ILiveTransport::ActiveLinkCounters`; a relayed call reads the association under its carrier) or, on a hop, the link to the relay (`LiveRelayHealth::link`). Informative only: media is BestEffort, so these figures do not grade the call; debug subtitle + rich diagnostics behind profile `call_diagnostics` or `--debug`; `media_health` INFO ~2s (also the video thread's stage and frame-fetch time, `vstage=` `vstage_ms=` `vfetch_ms=`) |
| Blind SFU protocol | pp-cpp-mesh | `MediaRelayServer` | Unchanged |

UI must not choose P2P vs SFU. It posts clicks to `CallSessionManager::Apply` and paints from session + the projected phase; it does not invent listen or media policy.

---

## Major systems (relationships)

### The profile session / CallStack (through the app's calls participant)
`CallStack` (`feature/calls`) is a **phase assembler** ([V040](../../projects/p2p-av-calls/DECISIONS.md#v040--callmediaplane--callstack-ownership-collapse) / [V041](../../projects/p2p-av-calls/DECISIONS.md#v041--calllifecycle-signaling-ports--stack-composition-root)): profile stores (`ICallSessionStore`, `ICallMediaKeyStore`, `MediaEngine`), `CallDevice` (the parts: the seat, the workflow, the calls and their media, …) with `CallSessionManager` over it, and live's `LiveHost`, which owns the pair transport; the device keeps the device-level 1:1 deps (`AttachDirectPath` on the host's transport) and the inbound doorway; each call's 1:1 path (`CallDirectPath`) is built for that call by its `CallMedia` on first use and lives with it ([V056](../../projects/p2p-av-calls/DECISIONS.md#v056--device-level-and-call-level-the-media-paths-are-per-call-objects)); each call's group path (`CallHopPath`) is built the same way from the device's `LiveHopService`; the seat sits beside them; the dial registry + listen book, circuit reach and rendezvous parking live in the hub-owned **`MeshConnectivity`** (pp-cpp-mesh `connectivity`) and the media_relay client in **`MeshMediaRelay`** (pp-cpp-mesh `media_plane`, L015), which live's **`LiveMeshNetwork`** binds once for every product: its owner makes it and lends it in `CallStackDeps::network` (without one, the stack makes its own from the deprecated `connectivity` / `media_relay` fields), and closes it after `ResetSessions`. The stack hands the device the binding's pair reach and relay deps, and subscribes to its news (a relay chosen, a punch request, a network change), each posted to the calls owner. The call-scoped listen's *desire* is "a call is shown" (`LiveCalls::Phase() != Idle`); the stack wakes Hub sync when it flips. The hub never names the stack: the app's calls participant (a `SessionParticipant` of the app's profile session) owns it, builds `CallStackDeps` from what the session gives (the profile's stores and the system-control registry, the neutral mesh objects) what its mesh part lends (`SessionMesh`: what the mesh's reach reads, the prefetch, the ephemeral listen's re-evaluation; who may learn our address and the config snapshot are the app's mesh owner's) and what its messaging part lends (delivery through the current orchestrator), and maps the session's lifecycle hooks onto it: the hub reports its lifecycle points to the session (its one `HubLifecycleListener`), which runs calls, then broadcast, at each (in reverse on the way down). Calls sees the layers below only through role interfaces ([V055](../../projects/p2p-av-calls/DECISIONS.md#v055--call-model-first-one-owner-per-fact-calls-down--events-up-one-media-call-per-device)): the chats a call starts from (`ICallChats`) and where an unsent summary lands (`IThreadTranscript`), the contacts (`IContactBook`), this device's account without its keys (`ILocalAccount`: the account id and the call floor), what a call costs (`ICallBilling`, which `calls_binding` answers with pricing's), and delivery's ports — the media key rides the lane message itself, whose copies delivery seals per device of the peer's; calls hold no session key of their own. The session's mesh part owns mesh admission, LAN mDNS and the call-scoped listen's *execution* (`SessionMesh::SyncMobileEphemeralListen`); the hub keeps inbound control routing via `RelayReceivePipeline` → `ApplyInboundControl`. Build/teardown order: the profile session opens the profile → Hub `Initialize` → (reported to the session) `OnStoresOpened` → `CallStack::InitializeStores`; each messaging stack built → `OnMessagingBuilt` → `BuildSessions` (once: while sessions exist it keeps them — Amp attach no longer rebuilds them, which dropped a call already ringing over the relay); mesh up → `DetachMeshMedia` → `MeshConnectivity::Wire` → `MeshMediaRelay::Wire` → `OnMeshServicesStarted`; capability refresh → broadcast reset → `DetachMeshMedia` → `ResetRelayClients` → `Wire` → `RebindMeshMedia`; `SessionMesh::StopMesh` → `InvalidateAsyncOps` → `PrepareForMeshStop` (bracketed by mesh circuit aborts) → relay client reset → `mesh_->Stop()` → `FinishMeshStop` → `ResetAfterMeshStop`. Do **not** recreate the dial registry or a call's 1:1 path mid-call on a call-scoped listen sync — the paths are rebuilt only when the transport changes (`AttachDirectPath` with a new transport drops them and the doorway). `MeshConnectivity::Wire()` / `MeshMediaRelay::Wire()` are mesh-only; `BindMediaProducts` on the stack follows — keep both thin under the general function-complexity convention.

| Piece | Owns | Standing ptrs to siblings | Bind-only / ports |
|-------|------|---------------------------|-------------------|
| **CallStack** | `unique_ptr`s + deps | all siblings (composition root) | wires everyone |
| **LiveMediaClaim** | exclusive media epoch (owned by `CallDevice`) | none | teardown hooks from the device |
| **LiveMeshNetwork** (live's; lent in `CallStackDeps::network`) | the connectivity's punch and relay-chosen hooks, its users | borrows `MeshConnectivity` + `MeshMediaRelay`, asks for the `MeshHost` | `PairReach`, `HopRelay`, `Subscribe` |
| **CallDevice** | the parts + their wiring | stores (ctor); owns Workflow + LiveCalls + LiveCallMedia (each call's `CallMedia`, which owns its 1:1 path and group path) + the hop service (the seat and the inbound doorway are the lent `LiveDevice`'s) + control / keys / billing / reach signals; builds each call's paths and the parts' ports | `SetNodePorts` (once, from the stack), `SetOutbox`, `AttachDirectPath`, `SetMediaRelayDeps` |
| **CallSessionManager** | UI intents + inbound call control | the device (ctor) — the parts it drives | none |

### CallSessionManager and CallDevice
**`CallSessionManager`** decides what the user and the peers asked for: the UI's intents and inbound call control (who may send what), carried out on the device's parts; it owns nothing. **`CallDevice`** owns the parts and wires them (ports, path factories, the mesh glue), routes the events they report, and holds what the device shows. Durable session/roster work lives in the device's **`CallSessionWorkflow`** (V044).

**Should not own long-term:** libp2p stream lifecycle details, SFU quote/attach loops, or duplicated “if N≥3 …” trees in every accept path. The N→path pick lives in **`LivePlannerSelectLogic`**; Accept arms the 1:1 path **or** the group path via `OnLocalAcceptJoined` / `ScheduleStartDirectMedia`. SoftMigrate relay-cap nudge is **`CallHopPath::OnPeerMediaRelayCapLearned`** (N≥3 / attach-wait only).

### CallSessionWorkflow (V044)
Durable multi-party session/roster executor (store mutations + `CallSessionLogic` transitions + invite/leave/inbound arms). Side effects via clustered **HostPorts** (`wire` / `duplex` / `hop` / `chrome` / `reach`) from CSM — **not** a second chrome `CallPhase` machine.

### CallHopPath (V046/V047)
One call's group path (V056: built by the call's coordinator from the device's `LiveHopService`, which holds the relay deps, ranking and planning). One object ([V057](../../projects/p2p-av-calls/DECISIONS.md#v057--the-calls-media-is-the-paths-only-way-to-the-engine-parts-report-events) 6): its steps of the session's path (`StepPath`), the move to the hop (SoftMigrate), the attach and the guest reattach, over one hop state it alone writes — its attach report (`InboundAttachGate`), the group's relay (`CallGroupRelay`), and its path manager (live's **`LiveRelayPath`** since live-sessions S4b: the take in flight and its number, one next take, the dial, the hop attached / attaching, the attach wait on the policy's window, the guest reattach loop's attempts, backoff and steady pace, their timers; each choice asked of calls' `CallLivePolicy`). Its data plane is **`LiveFrameChannel`** (live's `LiveFrameChannel` since live-sessions S3, shared with the relay's I/O threads): it seals and opens the call's frames with the call's key ring (`LiveKeyRing`, the session's one), hands them to the call's `LiveEngineHandle` (live's `LiveEngineHandle`) and the relay client's send port, and keeps the publisher stream ids; the frame sink and send function hold the channel, never the path, and read what the path publishes (`LivePathView`: the wanted streams, the ring, the frame context, the port) once per frame. The device's `LiveHopService` opens a `LiveSendPort` onto the mesh's relay client and closes it before the relay deps change (a frame on its way is waited out; none reaches the old client after); each hop path takes the new port in `OnRelayDepsChanged`. The path takes its seat through live's **`LiveRelaySeat`** (the attach through the mesh, the frame reader, the subscriptions, the transport-loss watch); the path decides which hop, when, and what the call's members are told (`call_sfu_attach*`), and drives the guest's reattach loop its path manager keeps. The device fills its `HostPorts` (`CallHopPathHostPorts`), **`CallHopArmingPorts`** and **`CallHopPathSeatPorts`**. Since live-sessions S5 the path keeps calls' choices and words and live keeps more of the mechanism: what it tells the others goes as live's signals (`ILiveSignals`) through calls' **`CallLiveSignals`**, which puts each on today's `call_*` wire byte for byte (`EncodeCallLiveSignal`: a seat notice is `call_sfu_attach`, a seat's trouble `call_sfu_attach_failed`, a refusal `call_hop_refuse`, a keyframe ask `call_video_refresh`); the publisher's announce and its 2 s repeat are the path manager's (`LiveRelayPath::Announce`); the streams the hop carries (announced and joined, a publisher's first keyframe ask, a leaver's stream dropped) and V067's per-second liveness tick are live's **`LiveRelayPath`**, which reads the roster through its ports and reports what a step finds as `LiveEvent`s (who left, who is quiet, cut off, taken as gone, given up with a `LiveErrorCode`) — the path says them in calls' words and acts (the Reconnecting line, a rejoin, a leave). The relay leg also holds the call's key ring's install (V068's hold), adaptation's mechanism, and taking and keeping the seat — the attach on the hop or this device's own relay, the commit's generation fence and the engine's start for the seat, the guest's reattach attempt — asking the path (`ILiveRelayPathHost`) for calls' key, seat request, admission (the media seat's token, the arming, the call active), the engine's hold and words.

**Vocabulary ([V048](../../projects/p2p-av-calls/DECISIONS.md#v048--composition-vocabulary-no-upward-concepts)):** repo-wide — lower peers must not speak higher peers’ concepts. Topology embeds **`CallHopArmingPorts`** / **`CallHopPathSeatPorts`**; owned Workflow embeds migrate host/arming/seat ports; Bridge embeds **`CallDirectArmingPorts`** / **`CallDirectSeatPorts`**; The arming ports are queries only (may this path run now); what a part tells its owner goes up as events on the calls owner's queue — `DirectReport` (the 1:1 path), `HopReport` (the group path: progress, the chrome, a media error, the activity line, a leave), `WorkflowReport` (the workflow: the chrome, a notice, an inbox sync) — never through a port ([V057](../../projects/p2p-av-calls/DECISIONS.md#v057--the-calls-media-is-the-paths-only-way-to-the-engine-parts-report-events)). The 1:1 path's remaining host is `CallDirectPathQueries` (queries only). The per-call **`CallMedia`** holds the seat for its call and builds its paths (`CallDirectDriver`, `CallHopDriver`) from the factories the device binds; the paths reach it by call id. CallDevice / Topology private `Make*Ports` close over producers. These port bags move to events from the owned parts ([V055](../../projects/p2p-av-calls/DECISIONS.md#v055--call-model-first-one-owner-per-fact-calls-down--events-up-one-media-call-per-device)).

### LiveMediaClaim (V036)
Process-wide exclusive bind `call_id` ↔ duplex. `Release` = topology Detach then engine Stop; `NoteStart` invalidates in-flight Release; SoftMigrate re-points the engine under the same bind, without Release. Topology “active call” prefers `seat.IsBound`, not the engine's running session. One relay attach dials per session: the relay path's dial (`BeginDial`, S5e step 4; was the claim's attach ticket). The seat holds no media state and no path: how the call's media is doing and which path carries it are the call's (`LiveCall`, V055). **Per call (`CallMedia`):** `BeginDirect` (seat, then the direct driver connects), `HoldSeatForHop`, `ReleaseDirect` (Direct → Hop hand-off under the seat token); path ops require `AllowsPathOp(token)`; the device starts Direct via the call's media and releases the seat only (no parallel `StopMeshMedia` when seat wired).

### LiveCall and CallMedia
`LiveCalls` (owned by `CallDevice`, driven by the workflow) holds one **`LiveCall`** per call on this device from admission to close: who placed it, its peers, call state (Calling / Ringing / Accepting / Joined / Ended) and the end reason, named where the call ended. Persisted facts stay in `ICallSessionStore`. The ring the device shows is `LiveCalls::TheRing()` (the newest call still Ringing or being accepted); Accept / Decline without a call id take it, and the stored pending invite carries its content. What the device shows (phase, Status, the gates) is projected from the calls — see [Call lifecycle](#call-lifecycle). `LiveCalls` lives in `lib/calls` and knows nothing of media objects; **`LiveCallMedia`** (`feature/calls`, next to it in `CallSessionManager`) holds one **`CallMedia`** per admission of a call (created on first use; a re-admitted call id gets a fresh one, a call `LiveCalls` no longer keeps loses its): that call's use of the one engine and the seat. Both path drivers start and stop the engine through it — `StartEngine(path, send)` takes the seat, starts (or re-points) the engine and marks the seat on the path; the drivers reach it through `CallDirectPathQueries::CallMediaOf` (Bridge) and the topology host's `call_media` (hop workflow). It also owns the call's media path: at each join (`DecideOnLocalAccept` / `DecideOnRemoteAccept`) it asks the hop driver (`CallHopDriver`, implemented by `CallHopPath`) whether the group path takes the call, and records `CallMediaPath` (Undecided → Direct → Hop; a call never goes back from Hop). The 1:1 start (`BeginDirect`, via the Bridge as `CallDirectDriver`) and the Direct → Hop hand-off (`HoldSeatForHop`, `ReleaseDirect`) run through it, and the Bridge asks it — not Topology — what the group path is doing (`HopAttached`, `HopInFlight`, `ExpectsHop`, `ExpectHopAttach`). The call's devices (mute, camera with the hop's adaptation, keyframes) go through it too; stopping a call's media is `LiveCallMedia::StopMedia` (seat release, or each driver with no seat), and before a call takes media `StopMediaExcept` stops what an ended call left running.

### MediaEngine
Single A/V device for the process (owned by the seat’s bound call). Each Start makes a new media session inside it; `Stop` (or a Start for another call) retires the running one and returns at once — it drains a send already in flight, then the session joins its threads, releases the audio devices and only then waits for its video thread, on a cleanup thread of its own ([L016](../../projects/media-client-layers/DECISIONS.md#l016--no-control-thread-waits-on-hardware-per-session-media-a-background-cleanup-devices-with-budgets)). So a camera or encoder stuck in the OS never holds the calls owner, and the next call gets the mic. An audio thread stuck in a device call (a read that never returns) lets the session's audio devices go after 1 s of its join: the next call takes them while the stuck one waits, and its endpoints close once it is out. The engine's health read never waits on a device call. Every hardware encoder and decoder runs behind `GuardedVideoCodec` (a thread of its own, each call at most its budget); one that stops responding is dropped and replaced. Remote video is decoded outside the session's media lock, which playout, capture and the getters take. Under the lock the reader only finds or makes the stream's decoder (shared, with its own decode lock for one decode at a time) and, before a frame is shown, checks the session is still live and the decoder still the stream's. So a slow or wedged decoder holds only the packets of its own stream. A session refused a device (busy, or the family not responding) takes it when the arbiter can grant it; its first mic open waits up to 1.5 s for the session before it.

- **Direct 1:1:** `CallDirectPath` runs it (via the call's `CallMedia`) with a send fn wired to Amp call-media transport; inbound frames → `OnInboundPacket`.
- **Group SFU:** encode → `PacketSendFn` / inbound `OnInboundPacket` via `media_relay` (hop workflow, via the same coordinator).
- Capture/playback and camera stay off the libp2p IO thread (mic TCC can block).
- **Liveness (V067):** a capturing session sends an audio frame every 40 ms from start to stop; while the capture thread is held by device work, its silence keeper (`pp.keeper`) sends silence on the same sequence. `ReleaseRemoteStream` lets go of a publisher that left.
- **The screen** sees it as `IMediaView` (`CallUiBackend::Media()`): levels, frames, health, and the knobs that touch only this device's capture and display (flip, audio route, rotation, the UI tick's video upkeep). Session control — start, stop, packets, mute, the camera on / off — stays with the calls owner; the screen asks for it through the backend's intents.

### On hold and a paused camera ([V060](../../projects/p2p-av-calls/DECISIONS.md#v060--a-call-says-when-it-is-on-hold-or-its-camera-is-paused))
While the OS has the call's audio (a phone call, Siri, another app's call: iOS's interruption, Android's lost audio focus) `AudioSession::IsInterrupted` is true; the media goes on as silence, a starved capture is neither reopened nor counted toward giving up voice processing, and the interruption's end reopens the devices. On Android the end is the focus back — the call's audio mode, communication device and speaker choice are put back first (the other call changed them) — and a duck is no loss (`AudioFocusInterruption`). A loss for good (`AUDIOFOCUS_LOSS`: another app's music or video) gets no focus back from Android, so the app asks for it again when the user is back — `MainActivity.onResume`, and the reconcile tick once no other app plays — and a grant ends the interruption; until then the call stays on hold. `CallLocalHold` (feature/presenters; `CallController` hands it the OS's facts each tick) tells the call (`SetLocalOnHold`) — a hold the call cannot take yet (ringing out, no call media) is sent again at most once a second until it is told or the hold ends — mutes an open mic (unmuted at the end only if the hold muted it and the user did not touch it meanwhile) and rests the camera (a camera tap during the hold brings it back). The camera follows what the user wants (`CallLocalHold::WantsCameraOn`, which the button and our own tile show), and only opening is gated: a close takes effect at once, an open waits `kCameraSettleMs` (2.5 s, monotonic) after our last close, and after a real background (SDL `DID_ENTER_BACKGROUND`, via `PlatformLifecycleEvents`; the lock screen's inactive / lone active moves nothing) for a real return (`WILL_ENTER_FOREGROUND`) plus 2.5 s of staying active; the device is never opened in the background, and the automatic camera-on at a video call's start is the same wish. Every open goes through `SetLocalVideoEnabled`, which also clears `video_paused`; `SetLocalVideoPaused(true)` is the rest (background, hold). Both reach the others in the roster row (`on_hold`, `video_paused`; a paused camera is also `video_enabled: false`). The screen reads the 1:1 peer's row (`CallUiBackend::PeerMediaForCall`, in `CallMediaFrame`): "{name} stepped away. Please wait." (`call.status.on_hold_peer_named`; "They stepped away…" when the name is not known), "Camera paused", and no "Reconnecting…" or "no audio" while on hold unless the path is lost; on hold here the line is `call.status.on_hold_local`. On the person: an "On hold" pill under the name (1:1), on the tile with the picture dimmed (group, desktop cards), a pause icon on the roster chip; a paused camera's tile reads "Camera paused" (`ShellCallChromeRml`, `AppendHoldPill`).

### The call screen

`CallPresenter` and `CallController` (the app's: the screen's decisions and its rendering, the failed page, the desktop's card, the phone's chip) read the stack through `CallUiBackend` and post the buttons' intents to `CallSessionManager::Apply`.

### media_relay (mesh)
Desktop/org Node capability. Blind hop ranks contact∪seed hops, quotes, attaches, fans out `call_sfu_attach`. Mobile may host ephemerally on Wi‑Fi (V027) with contacts-only *new* sessions.

#### Group call hop — the rule now

This is the whole current rule for a group call's SFU hop. The decisions linked at the end are its history (some of what they say no longer holds); when they disagree with this section, this section is right.

1. **One picker: the owner.** The owner is the earliest-joined member (the initiator, until it leaves). Nobody else picks; every other member waits for the owner's `CallSfuAttach`. Nothing about a relay — a durable one being known, a member's Node being able to host — changes who picks. An ICE re-pick is the epoch coordinator's.
2. **Participants suggest** ([V050](../../projects/p2p-av-calls/DECISIONS.md#v050--group-call-topology-11-first-planned-hop-monotonic)): the owner plans a hop at `StartCall` from the invite list and sends it as `planned_hop`; each `CallAccept` carries a `CallHopReport` (planned hop reachable, hops reached, hops not reached); a newcomer that cannot attach names the hops it can reach in `CallSfuAttachFailed`.
3. **Eligible hops:** ones the owner can dial (a public address, unless the call is on one LAN-confirmed `Link`); none a joined member reported unreachable; a contact's node only with `caps.media_relay` (V030); with *Trusted relays only*, the trusted set. Phones never host.
4. **Order:** the owner's own Node, only when the call is on a LAN-confirmed `Link` (V035 PreferLocal — the owner's choice of itself); then **durable relays** — org seeds, directory and DHT `media_relay` nodes — the planned hop first; then contacts' nodes. An SFU's upload grows with the square of the members, which a home node runs out of first. `prefer_contacts_for_routing` does not apply to this hop (`DurableRelaysFirst` in `LiveHopPlan`, applied by `LiveHopRanking`).
5. **Monotonic** (V050): pick once at the third join, adjust once for an unreachable report, re-pick only for a newcomer the hop cannot serve; nobody leaving re-evaluates.

Not yet: a desktop Node in the call offering itself (first in its `reachable_hops`) for a small all-LAN call; load / RTT hints to choose among durable relays.

History: [V021](../../projects/p2p-av-calls/DECISIONS.md#v021--blind-media-forwarder-11-p2p-soft-migrate-to-group-sfu) · V023 · V028 · V029 · V035 · V050 · [V054](../../projects/p2p-av-calls/DECISIONS.md#v054--one-hop-picker-durable-relays-first-for-the-group-sfu) (which retired two earlier overrides: a phone owner deferring its pick to a "durable media_relay Node", and a non-owner Node picking itself).

**Mid-call invite and guests:** `CallAccept` reaches only the inviter (WaitForAttach); **CallRoster** drives `JoinedCountObserved` so the owner SoftMigrates; joiners without a hint WaitForAttach. Fan-out clears `quote_id` (peers `RequestQuote` locally). Call hop scope comes from joined peers' `listen_multiaddrs` (`Link` / `Site` / `Wide`; missing remotes → `Wide`); never fan out an RFC1918 PreferLocal multiaddr on `Wide` / unconfirmed `Link`; guests fail fast on a private hop multiaddr unless LAN-confirmed and ignore attaches for calls not active. A guest's attach failure → a rare hop-hint SoftMigrate under the per-call Attached/Attaching FSM (same hop = re-fan-out only; hints coalesce; generation bumps on Leave); the owner re-picks, sends the guest back to the hop it is itself seated on (at most twice, [V069](../../projects/p2p-av-calls/DECISIONS.md#v069--a-refusal-names-the-report-it-answers-the-owner-retries-its-working-hop-first)), or sends `call_hop_refuse` with friendly copy. The failure report carries a `report_id` and the refusal its `in_reply_to`; the guest acts on a refusal only while the report it answers is open (an attach begun since closes it).

**Call-scoped admission:** the first dialer (or local hop) that opens a `HostSession` for `call_id` must pass contact/scope admission. After that session exists, further dialers for the same `call_id` are admitted even if strangers to the hop (owner-picked hop serves the whole call, including mid-call joiners). Mobile stays non-Public for *new* sessions. The session exists while it has participants, and for a **60 s grace** after the last one leaves (a participant leaves when its channel ends — closed, reset, link dropped — not only on `detach`): everyone dropping at once (the hop's links flap, a path migration) can re-attach in any order. After the grace the call is over and the session is dropped; a new one for the same `call_id` needs contact/scope admission again.

**Guest duplex recovery:** if a phone’s media-relay client duplex dies mid-call (`CloseSession` / hop `CleanupParticipant`), `MediaRelayService` notifies topology; guests re-`AcceptAndAttach` + re-subscribe without restarting capture (keeps publisher `stream_id`): three quick attempts (400 / 800 ms apart), then one every 3 s from the third one's failure for as long as the call is on the hop (every 4.2 s until live-sessions S4b's fix: the third quick failure's 1.2 s backoff ran first) — calls' answer to live's `ILivePolicy::Recovery` (`CallLivePolicy::kGuestReattachQuickAttempts`, `kGuestReattachBackoffStep`, `kGuestReattachSlowRetry`; live-sessions S4) — a phone out of coverage comes back without its network moving, and a guest that waited for a move (`OnLocalNetworkMoved`, which still restarts the quick attempts) stayed out of the call for good (app lab `group_call_on_the_road`). A mesh stop and start under the call (the device's relay deps change: unwatch, rewire, watch) is the same loss: the old client's session went unwatched, so `OnRelayDepsChanged` takes a client with no session for the call as a lost session and starts the same reattach; a rewire that keeps the client and its session does nothing. Sends while the deps are cleared are counted drops. Logs: `DuplexFrameSession CloseSession reason=…`, `client duplex lost`, `Guest SFU duplex lost — reattach`, `Guest SFU reattach quick attempts spent`.

**1:1 → SFU track hygiene:** inbound call-media must map `remotePeerId` → that peer’s **Account ID** via in-memory `peer_id_to_relay_` (from Invite/Accept `libp2p_peer_id` and/or listen `/p2p/`), optional contact upsert, and bridge `NotePeerIdRelayMapping` — never `PeerIdentityForCall`, never hash bare PeerId. Works for **non-contact** call mates (map does not require a contact row). `BeginSession` / deferred `on_audio` rebinds when Account identity arrives after hello. After SoftMigrate attach, 1:1 `on_audio` is ignored; `ReleaseDirect` must **not** clear live media_relay tracks. Engine drops `stream_id==1` (empty identity).

**SoftMigrate 1:1 close race:** PreferLocal `ReleaseDirect` closes the call-media stream while capture stays up. Guests must not treat `read_eof` / `stream closed` as `ConnectFailed` when media is still active, SFU attach is expected (`Joined|Ringing|Invited` ≥ 3 / `sfu_hint` / attach-wait), or attach is already live. Hop side delays `ReleaseDirect` (~3.5s) and re-fans `CallSfuAttach` immediately before teardown (PreferLocal hop only — guests must not announce as hop owner).

**Video profile:** a call sends 640×360 at 15 fps (`kVideoFps`), 250 kbit/s (`VideoLevelProfile` level 1, `LiveAdaptation::kDefaultVideoLoBps`), H.264 Constrained Baseline with a keyframe every `kKeyframeIntervalSeconds` (3 s). A receiver that misses one asks for the next at once. The camera runs at the send rate (`kCameraFps` = `kVideoFps`): every frame it gives is sent and shown in the self-view (a 30 fps camera was tried: the sensor's power and a conversion per frame only the self-view showed, for little; a higher rate is for a path that carries more bits, not built). A frame is encoded only once a send interval has passed (`kEncodeInterval`), so a camera that gives more than asked is still sent at 15. The engine calls the UI back for each new self-view or decoded peer frame (`IMediaView::SetOnVideoFrame`), and the UI asks for a frame — at most one per `kVideoWakeMinIntervalMs` (30 ms, `TakeVideoFrameWake`; a peer frame right after a self-view one is drawn with the next), and the idle wait ends at once on it (a condition variable, not a 50 ms sleep slice). No frames, no extra draws: a camera off, a stalled peer or a minimized call cost nothing. Before, nothing woke the UI for a frame and both tiles were drawn only when something else did (at most every 0.55 s on the call screen), so both looked choppy. `media_health` carries `preview=` (self-view frames) and `enc_ms=avg/max` (encoder time per frame); `call.summary` carries `shown_self_fps` / `shown_peer_fps`, the new frames the screen drew per second while each tile showed (`rx_fps` / `tx_fps` are the engine's), and `low_power` when the call ended in Low Power Mode / Battery Saver (`DeviceVitals`: iOS and Android). With audio and overhead this fits a ~600 kbit/s phone uplink (lab `video_pair_narrow`). Each remote video stream's arrivals are counted where its packets reach the engine, before decoding (`VideoArrivalStats`: frames, lost, gap percentiles, stalls, bunched). The health snapshot carries them, and a `video.rx` metrics line per stream goes out as the session stops. The sending side's goes out with it: `video.tx` (frames and keyframes sent, frames adaptation `held` back, frames `unsent` for want of an encoder, an encoded frame or a send path), when the camera gave the session anything to send, so a stream nobody received is told apart from one never sent.

**Camera toggle:** `SetLocalVideoEnabled` → `MediaEngine::SetCameraEnabled` returns at once — it records the request and the display rotation (read on UI; iOS orientation is UIKit). The engine's video thread takes a `CameraDeviceLease` (opened on the `MediaDeviceArbiter` device thread), creates / configures the local encoder, and owns it (bitrate applied before each encode). `IsCameraEnabled` is true from the request until it is turned off or the open fails. Media adaptation never turns the camera off: when the path cannot carry video (`LiveAdaptation::Evaluate` → `video_fits` false: path pressure ≥ 0.75, or a hop quote too small for video after audio), `MediaEngine::ApplyTargets` with `send_video=false` pauses the video send. The camera, its preview, the user's switch and the roster flag stay. Video resumes with a keyframe when the path carries it again. The group path builds one adaptation input for every refresh and for each hop quote (`CallHopPath::RefreshAdaptation`: the call's `video_allowed`, mute, the engine's and the relay's pressure, the last quote), and refreshes it every second on the hop path's liveness tick, so a pause decided on a passing reading (the pressure while the call moves to the hop) never holds for the rest of the call. A pause for path pressure ends only once the pressure has stayed under 0.75 for 3 s (`LiveAdaptationSteadier`), so a path near the line does not turn video on and off every second; any other change applies at once. Each change of the decision is logged (`adaptation video=on|off reason=…` with its inputs). A failure is taken once by `CallPresenter` (`TakeCameraFailure`, each in-call refresh), shown, and withdrawn from the roster with `SetLocalVideoEnabled(false)`. A camera that is busy (another holder) or not responding is not a failure: it stays on (`CameraWaitingForDevice`), the person is told once ("Camera is busy — video turns on when it's free"), the roster keeps the flag, and the video thread opens it when the arbiter can grant it (L016). A device stuck for 30 s, or an encoder that stopped responding four times (`GuardedVideoCodec`: it is replaced three times first), gives the camera up: off, withdrawn, "… restart the app …". The camera button gates on `VideoEncoderAvailable` = host capability (`PlatformVideoEncoderSupported`, probed once), not on an open encoder. **Flip (phones):** while the camera is on, `CallPresenter::FlipCamera` → `MediaEngine::FlipCamera` turns the requested facing over (`CameraRequestFormat.prefer_front_facing`; each call starts front) and the video thread releases the lease and takes it again with the display rotation it already has; the roster's video flag does not change. The button (`call_in_progress_show_flip`, `ShowsCameraFlip`) shows on mobile next to a shown camera button that is on.

**Phone audio rules** (the device findings behind them: [projects/p2p-av-calls/DEVICE_NOTES.md](../../projects/p2p-av-calls/DEVICE_NOTES.md)):

| Rule | Why |
|------|-----|
| Speaker and mute are separate: `call_speaker` only routes (the Call claim's output choice, `AudioOwner::SetOutputChoiceAndWait`; `AudioSession::SetSpeakerphoneOn` is its deprecated form), `call_mute` zeros PCM (`SetMuted`) | A route change must never silence the uplink |
| The speaker toggle works whenever a call is on screen — ringing out, connecting (Answering), in the call — not only once media runs; the choice is the call's: routed at once while ringback or media holds the session, else when media takes it; kept across `Deactivate` (a media rebuild re-applies it), cleared by `CallPresenter` when no call is left | A tap before the call connects is not lost, and a failover mid-call does not drop the user back to the earpiece |
| Android applies the route synchronously and re-asserts `MODE_IN_COMMUNICATION`; a speaker toggle or a SoftMigrate send-swap reopens the call's audio devices (`RequestAudioDeviceReopen`, on the `MediaDeviceArbiter` device thread) | SDL's reopen must see the new route |
| Android 12+ picks the call's communication device itself (`setCommunicationDevice`, never the deprecated `setSpeakerphoneOn` on top, which would undo it): the loudspeaker when chosen, else a connected headset — hearing aid, wired, USB, Bluetooth (LE or SCO) — else the earpiece; the route is chosen when the call takes the session (before its devices open) and on each speaker toggle. Older Android routes only earpiece / loudspeaker (wired headsets switch by themselves) | A connected headset is used as it is for the phone's own calls; turning the speaker off goes back to it |
| Capture recovers like playout (AAudio `DISCONNECTED` → Recover); the speaker route is applied only when it changes; a capture open retries with backoff after a short settle; capture starved > 500 ms keeps encoding silence and asks for a reopen | OEM route changes drop the mic mid-call |
| Phones play and record as voice communication (`SDL_HINT_AUDIO_DEVICE_STREAM_ROLE=Communications`, `SDL_HINT_ANDROID_AAUDIO_INPUT_PRESET=7`), with voice-call audio focus, API 31+ `setCommunicationDevice`, and a floor on `STREAM_VOICE_CALL` | Media usage is ducked under communication mode (a whisper-quiet speaker); the preset engages OEM AEC / NS |
| A device without a built-in earpiece (`hasCallEarpieceRoute` false: tablets) has no speaker toggle and plays on the speaker with `MODE_NORMAL`, a `STREAM_MUSIC` floor and no VoIP AAudio hint | Toggling there changes nothing; below API 28 voice usage is unavailable and media would be ducked |
| `media_health` logs each received stream (`rx_streams=<id>:n=/age=/lvl=`) and `mic_lvl` / `peer_lvl` | A stale track hides behind the stream count; levels tell encoded silence from a forwarding fault |
| `media_health` logs the video thread's stage and clock (`vstage=` `vstage_ms=`) and how long it has been inside one camera frame fetch (`vfetch_ms=`); past 2 s that is one `warning` and one `call.video_thread_stuck` per spell | A repeated stage (no frame, sleep, ask again) keeps its clock, so only the fetch time tells a thread stuck in the capture stack from a quiet camera; the point is the 2 s tick, which also runs while the app is in the background |

**Echo cancellation (macOS VPIO):** a duplex call first asks the arbiter for a voice duplex (`AcquireVoiceDuplex`): the backend opens one OS voice-processing unit (`VoiceProcessingIo`, Apple VPIO — AEC / NS / AGC with its own playback as the echo reference) and hands out a mic and a speaker lease sharing it; the unit closes on the device thread once both are released. Other platforms' stub answers "unsupported" and the call takes separate SDL leases. A default-device change or a reopen re-acquires the pair whole (a half never reopens alone); three starved-capture reopens in a row fall back to SDL for the rest of the call. Playout is clocked from the speaker queue (one render chunk + a frame for VPIO), the jitter buffer holds Opus packets (in-band FEC decoded on a gap, PLC otherwise), and the capture-side `NoiseSuppressor` runs only without VPIO.

**Audio packets:** a sent Opus packet holds 40 ms. That is half the packets of 20 ms, and with them half the per-packet headers: about 41 kbit/s less on the wire per stream to the hop, for 20 ms more delay ([A029](https://github.com/people-post/pp-cpp-amp/blob/main/docs/architecture/DECISIONS.md#a029--a-smaller-packet-one-sealed-header-derived-nonces-no-second-tag)). Playout runs in 20 ms slots and plays any packet length a peer sends, read from the packet's own Opus header; a 40 ms packet plays over two slots. The jitter buffer's delays are in milliseconds and counted in the sender's packets: a 60–300 ms adaptive target (3–15 packets of 20 ms, 2–7 of 40 ms) and a 400 ms cap (V065's budget). It catches up by skipping decoded silence, never by playing faster; past the cap it skips silence first and cuts speech only when the buffer's head is speech. An outage's backlog (a packet later than the target's top, and those behind it) does not raise the target; an underrun waits up to the target's top, then conceals. A lost packet is concealed as long as the packet before it. Health: `audio_io=vpio|sdl|none`, `io_underruns`, `fec=`. `media_health` also carries `mic_missing_ms=`; `call.summary` carries `mic=0/1` (a capture device was open at some sample), `aec=0/1` (the call ran on the voice-processing path at some sample), `no_mic_s` (seconds a wanted microphone had no open device, from the third second) and `q_nomic_pct` (the share of the call whose page grade was `NoMic`; the `q_*_pct` follow the grade the page used, so a desktop call without a microphone is filed under what the page showed and a phone call with real no-audio is `q_noaudio`, and the seven percentages sum as before; the microphone fact is `mic` and `no_mic_s` on every platform). Engine file-log lines (`MediaEngine`): `mic wanted but no capture device is open: began` / `ended after_ms=…` with `audio_io`; the audio-device messages that went only to the console now also reach the file. Written wherever the QA origin is compiled in (today every iOS build, the TestFlight one that becomes the store release included; `CallKitDiagnosticsEnabled`, `AudioSession::SetDiagnosticsEnabled`): `Platform.CallKit` lines `callkit shadow_call_reported` / `shadow_call_ended` / `audio_session_activated` / `audio_session_deactivated` with a monotonic `t_ms`, and `AudioSession` `tone stream closed holder=… since_stop_ms=…` when a ring tone's stream has closed — timestamps and flags of our own call provider only, nothing about other apps, and they leave the phone only through the user's own "send logs" with log collection on.

**Audio playout** ([V066](../../projects/p2p-av-calls/DECISIONS.md), within V065's budget): every frame carries its capture time (`capture_ts`), and the jitter buffer (`AudioJitterBuffer`, `AudioPlayout.h`) schedules by it: a playout head on the sender's clock, a packet played its target delay (60–300 ms, at most 400 ms queued) after it arrives. A capture-time gap with no `seq` missing is a sender pause (a Siri interruption or a hold, a speaker toggle, a mute): silence, and the packet that ends it plays on time. A missing `seq` is a loss: concealed, with FEC from the next packet when it is in. A packet whose time the head has passed is a late drop (`jb_late_drops` in the `media_health` line), which is what a network gap's stale backlog becomes. An underrun waits up to the target's top, then the head moves on with the time. Clock drift needs no estimator: a slower receiver sheds the excess in silences, a faster one's underruns move the schedule later. A new sender `instance` starts the buffer over; a stream that is only late for a second is re-timed, so none is late forever. The sender counts capture time in its packets' own length while the microphone streams (`AudioCaptureClock`), so read jitter never moves it, and steps it to the steady clock across a gap.

**Media frames:** every path sends the same media frame ([A029](https://github.com/people-post/pp-cpp-amp/blob/main/docs/architecture/DECISIONS.md#a029--a-smaller-packet-one-sealed-header-derived-nonces-no-second-tag) H2), sealed once end to end under the call's media key, with a nonce derived from the frame's channel, stream, sender instance and seq and the key epoch. The engine draws its sender instance when it starts and counts audio and video from 1 under it. The 1:1 path renumbers audio for each media session (`CallDirectPath::audio_seq_`) and draws a new instance with it; its video keeps the engine's. Each 1:1 leg and each hop send function has its own `MediaFrameSendGuard`, as each has its own key.

---

## Internal design

### Pure units (`lib/calls` and live's `lib/live`, gtest — no libp2p)

| Unit | Job |
|------|-----|
| `SoftMigrateLogic` | Who picks: the owner only ([§ Group call hop](#group-call-hop--the-rule-now)); `JoinedCountObserved` / `RemoteAcceptObserved`; ICE → coordinator |
| `CallHopAttachLogic` | What the attach wait's end means (**a migrate in flight has 30 s more, then it ends too**); fan-out detail with empty `quote_id`; publisher stream id; hop-hint owner decision |
| `ParticipantLivenessWatch` / `PublisherFrameFreshness` | V067: 3 s → reconnecting, 30 s → gone, our side's pauses and sleep, fresh frames only; cut off ourselves → ask back in ([§ Participant liveness](#participant-liveness-v067)) |
| `LiveKeyRing` (live's `lib/live`) | V068: which epoch seals and which open ([§ Media key rotation](#media-key-rotation-v003-v068)) |
| `LiveMediaHopRank` (live/hub) | Contact∪seed rank; `ExcludeSelfHop` — calls orders the group hop itself (`PreferLocalMediaHop`, `DurableRelaysFirst` in `live/hub/LiveHopPlan`) |

### 1. `CallHopPath` (feature adapter)
Responsibilities:

- Hop `Apply` / On*; SoftMigrate / attach / guest reattach in the same object (V057 6; the V046/V047 split is merged)
- Hop ranking via `IMediaRelayClient` / `IDialRegistry`; attach-wait via `CallHopAttachLogic`
- Eject joiner when migrate fails but 1:1 P2P remains

State clusters (V047 on Workflow; Topology refs): SoftMigrate flight, attach-wait, inbound attach gate, guest SFU session, publisher streams, SFU surface.  
Session manager asks: “joined count is now N — what media action?”

### 2. `CallDirectPath` (feature)
Responsibilities:

- `StartMediaAsOfferer` / `Answerer` + `Schedule*`
- Builds the connect request (bundle params with calls' seal context `CallMediaPairContext` + link request) and hands it to the call's session (`LiveSession::ConnectPair`), which holds the [`LivePairPath`](../../modules/live/hub/LivePairPath.h) (live's `LivePairPath` since live-sessions S3, with its Diag lines `LiveConnectDiag` and the receive side: the 1:1 frames on the transport's I/O through its `ReceiveGate`), which per attempt asks [`PeerReachCoordinator`](https://github.com/people-post/pp-cpp-mesh/blob/main/include/mesh/reach/PeerReachCoordinator.h) for a link and opens the bundle on it (hello/ack, AEAD Opus)
- Call-side hooks only: path label, commit Connected / fail the connect when the sequence finishes; `exclude_direct` after TX-only
- **Failure decision** (`DecideConnectFailure`, [`LivePairPathLogic.h`](../../modules/live/LivePairPathLogic.h)): when the sequence gives up — commit if direct media is already up, one short grace if the peer's hello is mid-handshake (B44), else the connect fails: `direct_report::MediaFailed`, and a 1:1 call ends on it (S5e step 3; a later connection for it resumes nothing)
- `ReleaseDirectTransport` on soft-migrate (keep engine capture for SFU)

Does not decide SFU. Topology calls `StartDuplex` / attach via session or engine APIs.

**Link / channel / call layers.** `LivePairPath` knows the bundle protocol (params, ConnectAsync, MediaReady) and retry policy but not the call product (no engine, seat, SFU); a give-up is an event, dropped if Abort / Start ran since. Inbound hellos reach the bridge only through `LiveInboundPorts` (session open, load / request key, accepted → callbacks) on the calls owner; the bridge maps the dialer's mesh PeerId to the roster identity (mixer stream id) as its own event, queued ahead of the bundle's callbacks. `PeerReachCoordinator` takes mesh dial keys (PeerId first, aliases after) and a mode, and returns a Connected link kind (`Direct` / `Punched` / `Relayed`). It knows no call id, media key, roster identity or SFU state. **Glare (simultaneous open):** when both sides send a call-media hello on one link, exactly one wins — `LocalWinsPairGlareForRoles`: offerer beats answerer; equal roles (e.g. two retries) fall back to the PeerId order. The winner rejects the inbound hello, the loser yields its outbound and adopts the inbound. **One peer per bundle:** once a call's bundle is bound to an authenticated PeerId, a hello for that call from another PeerId is refused (`RejectPeer`, ack reason `peer`) in every phase — it never passes for the answer of a peer that lost glare, nor replaces a reconnecting bundle. A hello stands in for the answerer's `CallAccept` (B30) only when its PeerId maps to the account (contacts, or a PeerId learned from a signed invite / accept); one from an unmapped PeerId only labels the stream until the real accept lands.

**Threads:** bridge state, `LivePairPath` sequence state and engine `StartDuplex` / `Stop` belong to the calls owner (`CallStack`'s `RuntimeOwnerExecutor` → media-sessions owner). The SFU attach completion (`CallHopPath::CompleteHopAttach`: `StartDuplex`, adaptation, seat, hop planner) runs on the owner as an event after the attach network work; the topology's publisher-stream sets are mutex-guarded because relay subscription paths read them off the owner. Engine audio bitrate changes are applied by the capture thread before its next encode (Opus encoders are not thread-safe). `StopMeshMedia` and the connect coordinator's `Start` / `Abort` are owner-only (asserted in Debug) — the app's owner runners. The engine is stopped before the bridge is destroyed (its send / state callbacks point into the bridge). The bridge holds no dial registry, circuit reach or coordinator: `LivePairPath` owns the pair's `PeerReachCoordinator` over the `LivePairReachDeps` the bridge hands on, and link-state changes are its named operations (`ForgetPath` before a re-selection, `ReleasePeer` when the call no longer needs the link, `AbortCircuitAttempts`, `DialKeyFor` for account-alias vs PeerId dial keys, `PunchForDirect` for the upgrade). The bridge maps call knowledge onto it: account → PeerId resolution, offerer → `Reach`, answerer → `Await` (invite/accept is the agreement that the peer reaches; the coordinator does not negotiate roles). All reach state lives on the Coordinator strand; the bridge's attempt state is owner-only.

### 3. `CallSessionManager` (intents + inbound)
A thin `ApplyInboundControl` switch → `CallSessionWorkflow::HandleInbound*` and the call's media, beside the UI's intents; the parts are `CallDevice`'s. Store mutations and invite/leave arms live on the Workflow (V044).

### 4. Inbound control flow

Call control reaches the calls owner through `CallInboundPort`, which the stack binds on build and unbinds on
teardown; to delivery it is the `call` **system-control family** (`calls_binding`'s `CallControlFamily.*`).
Every signaling type rides the **control lane** (`CallControlClient::SendDirect` → `send_control`): applied once while fresh, never a
transcript row, no thread. A live call holds key rotation and defers background history sync.

**Who may send what** (all on the signed sender): an invite's `inviter_identity` must be its sender
(`ShouldIgnoreInvite`; one naming someone else does not ring); every other control except the
`call_summary` applies only when the sender is the call's initiator or a current participant —
invited, ringing or joined (`SenderIsInCall`).

**History** is one `call_summary` per call (`CallSummaryDetail`: outcome, media, talk time, group or
not), written when the call ends (`CallSessionWorkflow::SendSummary`), worded from the reader's side:

- **1:1:** the starter sends it into the call's thread as a normal chat message (both sides and all
  their devices read it; kept locally when it cannot be sent or the app is going down). Talk time runs
  from the answer. "Outgoing voice call · 3:21", "Missed voice call"; quiet unless it is a call we missed.
- **Group:** a group has no one view of a call, so each device keeps its own summary of its user's
  part (not sent): "Group voice call · 12:03" from when it was in the call with someone else,
  "Missed group voice call", "Declined group voice call". It is written when this device **leaves**
  (the call usually goes on for the others), under the fixed message id `call-summary:<call_id>`
  (`GroupCallSummaryMessageId`), kept through `ICallLines::Keep` (the thread store's one-statement `UpsertMessage`) so the
  leave, the call's end and a restart cleanup cannot make two rows. A later leave (leave, rejoin,
  leave) rewrites it: talk time runs from the first join to the last leave, the gap included (the record
  keeps `talk_started_at`, because a rejoin's `joined_at` is that stay's); the call's end while back in
  counts the same way; the call's end after this device left (`CallEnded`) and a restart (`Orphaned`) never
  replace a record that exists (`MergeGroupSummary`).
- **A missed group ring counts as unread.** A group call someone else started that was still ringing here and ended with the user neither answering nor declining it (the ring ran out, the others hung up, the invite came too late to ring) is decided once at that moment (`IsMissedGroupRing`, `CallSessionWorkflow::EndCallLocal`, `RecordMissedGroupCall`; once per call id) and reported as `workflow_report::MissedGroupCall` → `CallDeliveryPorts::note_missed_group_call` → `MeshDeliveryOrchestrator::SurfaceParticipantEvent` (with the calls' words, `CallsParticipant`): the chat's one unread (not counted while that chat is open and looked at) and the same away notice a new message gets.
- Joining it later, or answering on another device of the account, does not take it back; a 1:1 call stays with the caller's summary message. Nothing is sent and no stored format changes.

**The call's thread** is local to each device: the starter's is the thread it called from; an
invitee resolves its own (`resolve_call_thread`, through `ICallConversation::ChatFor`, conversation's answer: the group's thread for a group call, else its DM
with the caller — the private one when there is one, else the public one, made when missing). Invites carry no
thread id. The resolution is the conversation's (`lib/conversation/LiveSessionConversation`'s
`ResolveSessionThread`: a group's thread is the one its messages are filed in, the group's target first, as the
receive's membership step finds it); a group's call never falls back to the DM, so a guest of a group's call, whose
device holds no thread for the group, gets none ([V062](../../projects/p2p-av-calls/DECISIONS.md#v062--guests-in-a-groups-call-labelled-brought-by-members-removed-by-owner-and-admins) 4: a guest has no chat history).

```text
ApplyInboundControl(type)                     (CallSessionManager, calls owner)
  CallAnsweredElsewhere   → own account only
  the sender gate (`WhoMaySend`, lib/calls/CallControlGate — V057): an invite from anyone the audience
                          lets through; CallAnsweredElsewhere from our own account; JoinRequest / Ended from
                          someone in the call or offered it (V053); CallMediaKey and RelayRefuse from someone joined;
                          everything else from someone in the call; the summary is not signaling here → anyone else dropped, silently
  CallInvite / Accept / JoinRequest / Decline / Leave / Roster / Ended / SfuAttach* / RelayRefuse / Remove
                          → CallSessionWorkflow::HandleInbound* (store rows, LiveCalls, then the paths:
                            Topology.OnRemoteAcceptJoined / OnInboundSfuAttach, media stop on end)
  CallMediaKey            → CallSessionWorkflow::HandleInboundMediaKey (with its sender's roster: CallKeyAuthority)
  CallCircuitR1 / CapsUpdate / PunchOffer / PunchAnswer → the reach signals
  CallSummary             → ignored (the summary is chat history); an unknown control_type → ignored
```

---

## Critical races (keep documented next to code)

These are architectural, not one-off hacks.

| Race | Direction / symptom | Mitigation (home) |
|------|---------------------|-------------------|
| 1:1 enters SFU wait | “group needs media_relay” on direct call | Topology: SFU paths only for N≥3; ignore stale `sfu_hint` on 1:1 (V025/V038) |
| Direct + Hop both StartDuplex | Brief hop audio then chrome “direct” / silence | The call's pick arms one path (LS009 change 8); a relay take supersedes a connecting pair (change 7); late work drops by the path's epoch and the take's number |
| 1:1 connect fail / hang | Connecting forever | The 1:1 path's health timer + ~75s timeout; the call ends with its end record (S5e step 3); tip via `PlatformUserHints` |
| Mid-call invite from 2nd peer | Chrome gone after 45s | The group path's `JoinedCountObserved`; a Move take + attach-wait timer (pm3); the path's take `Move` |
| macOS Local Network | Android↔Mac LAN libp2p dial | Packaged `NSLocalNetworkUsageDescription` (the app's); on 1:1 connect fail UI tips Local Network |
| Accept on UI / ring stuck | Samsung frozen Accept dialog | `Apply(AcceptClicked)` on the calls owner + Dirty-only chrome; see [Ringing handling](#ringing-handling) |
| Answerer media before `CallMediaKey` | Hello rejected / silent call | The key rides the invite, mandatory (LS009 change 2, S5e step 2): no key wait; a keyless invite fails the connect at once |
| Call-scoped listen on UI tick | UI hitch; `/tcp/0` advertised | Late bind in fork; lifecycle desire; start listen on IO; mDNS after bound port |
| Dual call-media dial (offerer fallback + late reverse-dial) | Connecting forever; Critical hello/ack deadlock; shutdown segfault | Offerer grace ≥ dial budget; async hello on host io_context; inbound hello answered at once on the calls owner, refused without its MediaKey (`LiveDoorway`, S5e step 2 — no thread waits) or once the call's relay has it (`takes_pair`, LS009 change 7); handshake deadline + `reset()` on timeout/Detach (do not trust peer); one-stream adopt; reject inbound while outbound hello (`offerer_glare` / HelloOutbound); `ClearInboundHandler` on teardown — **home:** call-media session SM ([SESSION_MACHINES.md](../../projects/p2p-av-calls/SESSION_MACHINES.md) / V033 s2a) |
| SoftMigrate ReleaseDirect vs duplex EOF | Local Detach then `on_failed` / ConnectFailed | Intentional Detach sets Detaching/Idle first; late `Fail` ignored when already detaching — bridge still suppresses ConnectFailed when SFU expected |
| Live vs TX-only | Connected chrome with no RX | TX-only grace (`LiveTxOnlyEscalation`) + circuit escalate; health NoAudio overrides Connected (V037/V039) |
| Simultaneous punch → dual-dial election drops the call's link | `Reconnecting…` flash on a healthy call | Quiet rebind onto the surviving link, loss reported only after 1 s ([K011](../../projects/call-path-resilience/DECISIONS.md)) |
| Answerer's hello reaches the offerer before its own media starts | Offerer joins that bundle with the default answerer role → nobody drives migrations | Hello-born bundle takes the complementary role; a joining local leg stamps its own ([K011](../../projects/call-path-resilience/DECISIONS.md)) |
| New path dies right after a switch (dual-dial election after an upgrade punch) | Call pathless while the path it left is still retiring; every re-anchor refused ("migration in progress") | Fall back onto the retiring path; the auto-migrate backoff is cleared so the winning direct link is taken before it idles out (K013) |
| Inbound placeholder keyed by channel id | Placeholder on one link collided with channel 1 on the next link → use-after-free | Placeholder key is unique per bundle (leg id + channel) |
| Channel closed by a send on the media thread | Lock-order inversion with the IO pump (coordinator `mu` ↔ link manager) | Close handling always posted to the IO strand (`PostChannelClosed`) |
| Hangup's media close reaches the peer before its `call_leave` (2026-11-06 device test) | Every remote hangup read "Mesh connect timeout" → ConnectFailed ("通话已中断"); a pathless end's close hung the other end up instead of reconnecting; the re-anchor reached without the pair policy / advertised relays | `bye` before the close; a close without it is a lost path; a connected leg's end is reported as dropped, never a connect timeout; the re-anchor builds its reach like the first connect ([K014](../../projects/call-path-resilience/DECISIONS.md)) |
| The app's hang-up stops the call's media before its leave (2026-12-18 device test, a relayed call) | The stop saw the call still open and closed without `bye`: the peer read a lost path and both ends showed `Reconnecting…` for ~200 ms before the end | `StopCallMedia` marks the call as being left first (`LiveCall::IsLeaving`): its stop says `bye`, and a leaving call's path reports are not news |

### Transport and path machines (V033 / LS009)

Product phases are the calls' projection (`LiveCall::Phase`). The session's path and the transports use flat enums + phase logs ([§ State machines a call runs](#state-machines-a-call-runs-as-built)):

| Concern | Home |
|---------|------|
| The session's path (Connecting / Live / Recovering, the relay take) | `LiveSessionPath` · stepped by `CallDirectPath` and `CallHopPath` |
| The pair bundle (glare, adopt, Detach, timeout) | [SESSION_MACHINES.md](../../projects/p2p-av-calls/SESSION_MACHINES.md) · `LiveLinkCoordinator` |
| `media_relay` inbound quote/accept/attach | pp-cpp-mesh · `MediaRelayAttachPhase` |
| `media_relay` client `AcceptAndAttach` | pp-cpp-mesh · `MediaRelayClientPhase` |

Do **not** introduce a host-wide inbound-request SM; leave chat/history/dial-back as procedures.

---

## Device level and call level

([V056](../../projects/p2p-av-calls/DECISIONS.md#v056--device-level-and-call-level-the-media-paths-are-per-call-objects).)

| Level | What | Rule |
|-------|------|------|
| **Device** — one of each, long-lived | `CallDevice`, which owns the rest of this row but the engine, the mesh services and live's device side; the media engine; live's **`LiveDevice`** (live-sessions S3, LS006: built by the app's profile session and lent to the stack — the seat, one call has media; the inbound call-media doorway `LiveDoorway`; the mesh's relay client as a published view with its send port; reset as new when the stack lets go); the mesh services (connectivity / reach, relay client); the hop service (`LiveHopService`: relay deps, hop ranking, hop planning); `LiveCalls` | never a "current call"; a call id only as an index (the doorway's, the seat's holder, planning's per-call reports) |
| **Call** — one per open call, admission to close | `LiveCall` (the call's facts); the call's media session (`CallMedia`), which builds and owns the call's 1:1 path (`CallDirectPath`) and group path (`CallHopPath`) on first use | a path knows its call; it reports to its session; Direct → Hop is a hand-off, never back — the 1:1 leg's media goes at the seat's commit and its link stays for control until the media stops; the call's paths share one "the hop carries this call's media" flag; only the session touches the engine — through the call's live session (live's `LiveSession` since live-sessions S3: it starts and stops the engine, holds the call's one key ring, which every hop attach seals and opens with, and the participants' liveness clocks) its paths get the call's **`LiveEngineHandle`** handle (live's `LiveEngineHandle`, over media's session port `IMediaSessionEngine`; [V057](../../projects/p2p-av-calls/DECISIONS.md#v057--the-calls-media-is-the-paths-only-way-to-the-engine-parts-report-events)): whether the engine runs this call and on which path (recorded by `CallMedia::StartEngine`; a stop from anywhere ends it), and the data plane, which reaches the engine only while it runs the call; a path never reads the engine's session id, never starts or stops it, and another call's leftover media is the device's to stop (the seat, `LiveCallMedia::StopMediaExcept`); the session manager reaches a path only through the call's `CallMedia` (its inbound, key, network and hop-control calls; `HandleDirectEvent` / `HandleHopEvent` by path serial; the screen's `PathsView`) |

A 1:1 call whose media failed for good has ended (S5e step 3); a group call's failed leg waits for its relay. A
second call ringing has a session but no path.

## Call state: one owner

`LiveCall` is the one owner of a call's state on this device; everything else reads it or sends it
events.

| `LiveCall` owns | Not anywhere else |
|-----------------|-------------------|
| Call state (Calling / Ringing / Accepting / Joined / Ended) and end reason; the accepting sub-state | no separate accept-in-flight flag |
| The path its join picked (Undecided / Direct / Hop) and the session's path as last reported; the Status (None / Connecting / Live / Reconnecting) and the take are projected from them; a 1:1 call's end record (its failure: kind, missing mic, seed unreachable) | the seat holds no media state; the session's path is the session's, the call keeps its view; the engine holds no call connection state |
| `live_since_ms`: when the call first went live, kept through failures, reconnects and path changes | the call timer and "was connected" read it, not the engine's per-path time |
| The recovery reason (`CallRecovery`: Migrating / WaitingForHop / Reattaching / HopLost) | one reason, not a flag per cause |
| The activity line (`LiveCall::Activity`: "Switching media path…"), written by the call's paths and the workflow | not a device-wide line: another call starts without it; the snapshot reads the shown call's. The error values (`last_error`, the media error) are one-shot notices the device keeps — they outlive the call |
| The path (Direct / Hop; `LiveCalls::Path`): the join's decision (`CallMedia::Decide*`, recorded by the workflow), Hop for good once a Hop status or a hand-off puts the call there | one value — not a copy in the call's media, not the engine's packet mode (`IsPacketMode` is true for 1:1 too); the screen reads it from `CallUiState::media_path` |

- **The session's path** (`LiveSessionPath`) is the one machine for how the bytes flow; the call's paths step it and report it to `LiveCall` (`NoteSessionPath`); nothing sets a media state beside it.
- **The seat** (`LiveMediaClaim`) is the exclusive lock only: holder and epoch.
- **The engine** holds no call connection state: whether media flows on the call's path is the path's fact (its stream committed, or the hop attached), reported to `LiveCall`; the screen reads the call (`IMediaView` has no connection state).
- **The stored rows** (sessions, participants, invites) have one writer, the session workflow; every other part holds `ICallSessionReader`. A call's group path records its hop, the one planning adjustment and an ejected participant through the workflow's `ICallSessionNotes` — each note changes one field of the row as it is then, never a whole row read earlier. The key exchange hands the workflow the epoch it minted or took; the session manager's mic / camera changes go through `PublishLocalMedia`.
- **The screen** reads one published snapshot (`CallUiState`) for owner state, and the stored rows through the stack's **`CallReads`** (the joined call, the top invite, a thread's joinable call, a call's peer / video / participants, the initiation offer) — never the session manager. The hub (`CallsParticipant`) and the session workflow ask `CallReads` the same questions; `CallStack::Calls()` is for the owner and tests. `DecideInCallStatus` is pure over it. The presenter keeps only UI latches (ring shown, a click the owner has not taken yet).

A 1:1 stream that ends because the call moves onto a hop not attached yet is `Hop: Waiting` — nothing
is live until the hop attaches (`LiveCalls::NoteDirectHandedToHop`).

---

## State machines a call runs (as built)

Measured again on 2026-12-10, after live-sessions S5e steps 1–7 (LS009). A **machine** is stored state that changes on
events: an enum field, or a set of flags that together stand for one state. A value computed when asked is a
**projection**, listed apart. The first measurement (2026-12-04, after S5c) found 18 machines in calls and live and 36
fences; eight machines held one fact, how the call's bytes flow. The target was
[live-sessions DESIGN § One machine per fact (target)](../../projects/live-sessions/DESIGN.md#one-machine-per-fact-target)
([LS009](../../projects/live-sessions/DECISIONS.md#ls009--one-state-machine-per-real-fact-planners-are-pure-functions-completions-carry-the-owners-epoch)).

### The machines

The owner is the calls owner (`kMediaSessionsOwner`) unless the row says otherwise.

| # | Machine (class) | States (exact) | The real fact | Owner | Driven by |
|---|---|---|---|---|---|
| 1 | `LiveCall`, in `LiveCalls` | `LiveCallState`: Calling, Ringing, Accepting, Joined, Ended; the end reason and record (data); the path the join picked (`CallMediaPath`: Undecided, Direct, Hop: Hop for good) and the session's path as last reported (a view) | This device's part in the call (social), and its pick of a path | owner | `CallSessionWorkflow` only (V055); the paths' reports set the path view |
| 2 | The stored session row (`CallSession::state`) | `CallSessionState`: Ringing, Active, Ended | The same, persisted (restart cleanup reads it) | owner writes | the workflow, in the same step as #1 |
| 3 | The stored participant rows (`CallParticipant::state`) | `CallParticipantState`: Invited, Ringing, Joined, Left, Declined, Missed (per person) | Each invitee's social state, and whether they are in | owner writes | the workflow |
| 4 | The session's path (`LiveSessionPath`, one per `LiveSession`; step `DecidePathStep`) | Idle, Connecting, Live, Recovering (`LinkLost`, `NeverHeard`, `SeatLost`), Stopped; the transport (pair, relay seat) and the relay take (Waiting, Attach, Move) as data; its epoch (`PathEpoch`) | How the session's bytes flow (LS009 machine 2) | owner (the session) | the pair's events (`CallDirectPath::Step`) and the relay's (`CallHopPath::StepPath`) |
| 5 | The relay executor (`LiveRelayPath`; no enum) | the take in flight (`in_flight_`, `flight_gen_`, `generation_`), one next take (`next_`), the dial (`dialing_relay_`), `attaching_relay_`, `attached_relay_`, `attach_waiting_`, `seated_`, the remote seat, the attempts (`attempts_`, `attempt_in_flight_`, `steady_pending_`), the stop count | The seat on a relay and what takes it ("one take, one next") | owner; `seated_` and `generation_` atomics read on relay I/O | `CallHopPath` (142 `path_.` uses, the take tickets among them) and its own timers |
| 6 | The pair executor (`LivePairPath`; no enum) | the connect sequence (`inflight_`, the path epoch it runs under), the upgrade, standby and re-anchor arms and their attempts, `tx_only_escalated_` | The pair link's connect and its recovery acts | owner | `CallDirectPath` (44 `pair_.` uses) and its own timers |
| 7 | The 1:1 failure (`CallDirectPath::media_failure_`) | None, ConnectFailed, Dropped | How a 1:1 path failed (the end record's kind) | owner | its failure steps |
| 8 | The media claim (`LiveMediaClaim`, device level) | the bound session and `epoch_` | Which session holds the device's media (V036) | its own mutex; used on the owner | `CallMedia` and `LiveSession` (Acquire, NoteStart, Release) |
| 9 | The participant (`LiveParticipant`) | `LiveParticipantState`: Admitted, Heard, Quiet, Gone, Left (Left from `in_session_`, the rest the clock's) | One person, present and heard (LS009 machine 3) | owner (the session writes) | `Admit` / `Remove` from the workflow; the liveness step on whichever path carries |
| 10 | The session's liveness (`ParticipantLivenessWatch`) | `cut_off_`, `shut_out_since_ms_`, `rejoin_asked_ms_`, `together_given_up_`, `disconnected_said_`, `live_since_ms_` | Whether this device is heard (V067 8) | owner | the relay path's liveness step, or the 1:1 path's health tick (`LiveSession::StepPairLiveness`) |
| 11 | The group's relay (`CallHopPath::group_relay_`) | the owner and the latest `{version, relay}` it said | Which relay the group is on (LS009 machine 4, change 5) | owner | the owner's notices; the hand-over |
| 12 | The relay seat (`LiveRelaySeat`) | the attaches by id; the loss watch (`watch_`) | One relay client attach and its loss | owner | #5 |
| 13 | The pair bundle (`LiveLinkCoordinator::Bundle`) | `LiveBundlePhase`: Idle, OutboundHello, InboundHello, AwaitingMedia, MediaReady, Closing; its paths by `LivePathSlot`; a migration; the reconnect window | The pair's wire protocol (V033, k3, k4) | the io lane, own lock | the wire, `ConnectAsync` |
| 14 | The doorway (`LiveDoorway`, device) | routes a hello to its session, or refuses it | An inbound pair hello before its session takes it | owner | hellos |
| 15 | The key ring's hold (`LiveKeyRing`) | `hold_`: none or holding (V068); `sealing_epoch_` | Which key seals | own lock, any thread | key installs, frames opened |
| 16 | Mobility (`LiveMobility`, `LivePathMobility`) | `MobilityClass`: Unknown, Stationary, Mobile | How stable a network attachment is (K004) | owner | attachment changes, caps |
| 17 | `BroadcasterWorkflow` | `Phase`: Idle, Attaching, Live, Recovering, Failed | A show's publishing | owner (`BroadcastHub`) | its outbox's events (S6 moves it onto #4) |
| 18 | `BroadcastViewerWorkflow` | `Phase`: Idle, Ticket, Admission, Attaching, Listening, Recovering, Failed | A watch | owner (`BroadcastHub`) | its events (S6) |

#5 and #6 are executors of #4: they hold the link or the seat and run what a step decides; the path's state is #4's.
Gone since 2026-12-04: the media Status as a machine (a projection now), both planners, the 1:1 media session, the
inbound attach gate's deferred notice (#5's next take), the claim's attach ticket (#5's dial).

**Projections** (pure, computed when asked): `CallMediaStatus` (None, Connecting, Live, Reconnecting:
`CallMediaStatusOf`) and the take for the screen's words (`CallMediaTakeOf`), `CallPhase` (`LiveCall::Phase`),
`CallArmedPlanner` (from #1's pick), `CallRecovery` (over #5), `CallScreen::Status` (`DecideInCallStatus`), the pair's
view of #4 (`CallDirectPath::PairPath`), `LivePairSessionPhase` and `LiveLinkPhase` (over #13).

### Generation counters, fences and claims

A **generation** is a number compared so that stale work drops. A **claim** says who owns the one thing in flight.
An **alive flag** is a lifetime token or a flag that stops work after teardown.

| # | Mechanism | Where | Kind | The race it guards |
|---|---|---|---|---|
| E | The path's epoch (`LiveSession::PathEpoch`): bumped by a pair connect and an abort (a stop, a release) | `LivePairPath::Handle`, `CallDirectPath::Handle` (each checks it once) | generation | Any completion of the pair's work the path has superseded since: the connect sequence's (was G17), the 1:1 path's stored steps, its hello grace, its escalation restart (was A3's per-step checks) |
| G2 | `LiveCall::instance_`, and the instance in each `LiveCallMedia` entry | `LiveCalls`, `LiveCallMedia` | generation | A call id admitted again |
| G3 | `direct_serial_` (and `next_path_serial`) | `CallMedia`; `ForDirectPath`, `FromDirectPath` | generation | The events of a 1:1 path object built since (a new transport) |
| G4 | `hop_serial_` | `CallMedia`; `ForHopPath` | generation | The same, for the group path object |
| G5 | `doorway_generation_` | `CallDevice`; `ForDoorway` | generation | A replaced doorway's events |
| G6 | `sessions_generation_` | `CallStack`; `ForSessions` | generation | Events queued for a device torn down or rebuilt |
| G7 | `followup_epoch_` | `CallSessionWorkflow` | generation | Its follow-ups after `DropFollowUps` |
| G8 | The peer bye's number (`last_peer_bye_`) | `CallSessionWorkflow` | generation | K014: a re-accept with its leave lost keeps the row's join stamp, so only the bye's own number tells its grace from the new join |
| G9 | `connect_generation_` (atomic) | `CallDirectPath` | generation (data thread) | An older `StartDuplex`'s send function drops TX after a release or an abort |
| G10 | `SeedParkState::epoch` (atomic) | `CallDirectPath` | generation (another thread) | A seed park that finishes after `ClearMediaFailure` |
| G11 | The relay take's number (`generation_`, `LiveRelayPath::Take`, `gen_at_start`) | `LiveRelayPath`; the take tickets in `CallHopPath` | generation | Every continuation of an older take; a take ends the flight while it is current. Not the path's epoch: that also moves on the pair's connect, abort and release |
| G12 | `attach_armed_` | `LiveRelayPath` | generation | The attach wait's deadline after a clear or a re-arm |
| G13 | `liveness_armed_` | `LiveRelayPath` | generation | A liveness step after a stop |
| G14 | `watch_` | `LiveRelaySeat` | generation | A loss reported by the previous relay's watch |
| G15 | Attach ids (`next_attach_`) | `LiveRelaySeat` | generation | An attach answer finds its own continuation |
| G16 | `epoch_` (`Token`; `MatchesToken`, `AllowsPathOp`) | `LiveMediaClaim` | generation | A release posted before a newer start cannot stop the newer session (V036) |
| G19 | Timer currency: upgrade, standby, re-anchor; `direct_health_timer_id_`, `reserve_renew_timer_id_` | `LivePairPath`, `CallDirectPath` | generation | A tick after its cancel |
| G20 | The path generation (`Path::gen`, the wire's `path_gen`) | `LiveLinkCoordinator` (io lane; on the wire) | generation | A migrate or release for an older path |
| G21 | The stop count (`stops_`, `stops_at_start`) | `LiveRelayPath::CommitSeat` | generation | An attach answering after a stop commits nothing (what the media cancel generation, G1, also did) |
| G22 | `seat_lost_armed_` | `CallHopPath` | generation | S5e 6d: a seat-lost-long check or a probe's answer after the seat came back |
| C1 | The take in flight and the one next take (`in_flight_`, `next_`; `HoldNext` picks by the group's version) | `LiveRelayPath` | claim | One take at a time, nothing cancelled mid-dial; a newer version replaces the waiting take (was C1, C3, C4) |
| C2 | The dial (`dialing_relay_`, `BeginDial` / `EndDial`) | `LiveRelayPath` | claim | One relay attach dialing per session: the same relay coalesces, another one waits (was the claim's device-level ticket) |
| C5 | `attempt_in_flight_`, `steady_pending_` | `LiveRelayPath` | claim | One reattach at a time (the path's Recovering spans the back-off between attempts too) |
| C6 | `inflight_` | `LivePairPath` | claim | One connect sequence |
| A1 | `chrome_self_` (`pp::Lifetime`) | `CallStack` | alive | Chrome callbacks after the stack goes |
| A2 | `objects_alive` (`Lifetime::Token`) | `LiveHopRelayDeps` | alive | The relay deps' objects a mesh stop replaces |
| A4 | `frames_ready` (atomic, per attach) | `LiveSeatAttach` | alive (data thread) | Relay frames before the commit |
| A5 | `ReceiveGate::open`, `rebind_not_before_ms` (atomics) | `LivePairPath` | alive (data thread) | Pair frames on I/O after the path goes |
| A6 | `shut_down_` | `LivePairPath` | alive | A start after shutdown |
| A7 | `shut_down_` | `LiveDoorway` | alive | A hello after shutdown |
| A8 | `alive_` | `LiveAmpTransport` | alive | The inbound handler after the transport is gone |
| A9 | `io_deferred` (`pp::Lifetime`), a leg's `finished`, `weak_ptr` ticks | `LiveLinkCoordinator` (io lane) | alive | Posts to the io lane after a stop |

Broadcast has one generation per workflow (`show_`, `watch_`, each with an atomic copy for the I/O-side "still
wanted" check), which `Handle` checks once before any step runs, and a `Lifetime` in each of its two transports.

Gone since 2026-12-04: G1 (the media cancel generation: G21 and `Admits` cover it), G17 (the pair's sequence: E), G18
(the key wait: LS009 change 2), C3 and C4 (now C1's next take), the claim's ticket (now C2), C7 (the failed call's
resume: change 1), A3 (`stopping_`: E and the path's Stopped).

### Counts

- **Machines:** 16 in calls and live (from 18), and 2 in broadcast. How the session's bytes flow is one machine (#4),
  with two executors (#5, #6) and the pair bundle (#13) below them; the media Status is a projection of #1 and #4.
- **States:** the path's 5, with 3 recovery reasons and 3 takes (from the planners' 14: `LivePairPlannerPhase` 8,
  `LiveRelayPlannerPhase` 6); `CallMediaStatus` 4 (from 11), a projection now; `LiveParticipantState` 5 (new: the
  participant's state was flags on its clock).
- **Fences:** 33 in calls and live: 20 generations (E, G2–G16, G19–G22), 4 claims (C1, C2, C5, C6) and 8 alive flags
  (from 36: 20, 7 and 9). Most that remain are a mechanism's correlation (which object, which timer arm, which attach),
  a data thread's, or the wire's.
- **Reads across machines:** `CallHopPath` uses the relay executor 142 times (137); `CallDirectPath` uses the pair
  executor 44 times (58) and reads the path (its pair view) 32 times, where it compared its own planner phase 21 times.

### What is left

- **The relay take's continuations are still `CallHopPath`'s to begin and end.** The take tickets name how each ends
  in one place, but the pick, attach and hint flows start their takes by hand. Moving every take into the executor was
  judged not worth the risk in the hottest, most race-hardened code (Hongwei, 2026-12-10: small, safe steps).
- **The arming ports stay as the path's way to read the call's pick.** They no longer read a Status.
- **Broadcast still runs its own workflows** (S6).

---

## File map

| Path | Role |
|------|------|
| `modules/calls/hub/CallStack.*` | Phase assembler — stores / engine / live's `LiveHost` (the engine lent, the device's live side, the pair transport, the doorway's routing) / `CallDevice` + `CallSessionManager` on the lent `LiveMeshNetwork`; publishes `CallUiState` |
| `modules/live/hub/LiveMeshNetwork.*` | Live's one binding on the mesh, per connectivity: what the pair and relay paths run on, both hooks, who may learn our address, our own addresses, network changes; made and closed by the mesh's owner, lent to each product |
| `modules/live/hub/LiveHost.*`, `LiveNoMediaEngine.*` | What a product builds once per device (live-products LP001): the engine lent or none, the device's live side, the pair transport, the doorway's routing by namespace (calls: `call:`) |
| pp-cpp-mesh `connectivity/MeshConnectivity.*` | Shared connectivity owner — dial registry + listen book, circuit reach built from `PunchIntroducerWalk` + `CircuitRendezvousCoordinator` (reachability), hop policy, local view (hub-owned, L015) |
| pp-cpp-mesh `media_plane/MeshMediaRelay.*` | Shared media_relay client, built on `MeshConnectivity` (owned by the app's mesh owner, L015) |
| `modules/calls/LiveCall.*` | The calls on this device: call state, per-call media progress, the V037 projection (phase / Status / gates) |
| `modules/calls/hub/LiveCallMedia.*` | Each live call's `CallMedia` (one per admission), the media resources they drive, stop / stop-except |
| `modules/calls/hub/CallSessionWorkflow.*` | Durable session/roster workflow (V044/V045), the rows' one writer (V055) — HostPorts clustered wire/duplex/hop/chrome/reach (V048) |
| `modules/calls/hub/ICallSessionNotes.h` | What a call's group path records on its row (hop, planned hop, an ejected participant), through the workflow |
| `modules/calls/hub/CallSessionManager.*` | The UI's intents and inbound call control over the device's parts |
| `modules/calls/hub/CallDevice.*` | The parts and their wiring: owns them, builds each call's paths and the ports (`Make*Ports`), routes their events (`Handle`), holds what the device shows |
| `modules/calls/hub/CallNodePorts.h` | What calls asks of this node and tells it, handed over once by the stack: answered by live's `LiveMeshNetwork`, the app and the stack; no mesh type |
| `modules/calls/hub/CallDirectPathQueries.h` | What the 1:1 path asks the device (queries only; what it tells is a `DirectReport`, V057) |
| `modules/live/LiveKeyRing.*` | One hop attach's epoch keys: which seals (a minted one once the others hold it), which open (V068) |
| `modules/calls/CallParticipantLiveness.h` | V067's windows, calls' numbers for live's watch |
| `modules/live/ParticipantLiveness.*`, `modules/live/hub/LiveLivenessStep.*` | V067's rule, pure: which frames are fresh (`PublisherFrameFreshness`), who is quiet / gone (`ParticipantLivenessWatch`, `LiveParticipantState`); the step either path runs (`SampleParticipants`, `ReportLivenessStep`) |
| `modules/calls/hub/CallDirectPath.*` | Amp 1:1 media — key defer, dial/retry, connect-fail; embeds `CallDirectArmingPorts` / `CallDirectSeatPorts` (V048); its connect sequence and receive side are live's `LivePairPath` (`modules/live/hub/`, aliased `LivePairPath` until S5's rename); the offerer's key resend answers the pair leg's `KeyNeeded` (live-sessions S5) |
| `modules/live/transport/LivePathsTransport.*`, `LivePairLegs.*` | The call-media transport (`pp_live_transport`: the realtime protocol's session on the live paths, a client of the mesh) |
| `modules/calls/CallMediaFrameContext.h` | The seal contexts of a call's media frames: 1:1 (`CallMediaPairContext`, which calls pass in the pair's connect params and the doorway's answer) and through a hop (`CallMediaSfuContext`, which calls pass to live's relay seat channel); live spells neither (live-sessions S5c) |
| `modules/calls/hub/CallHopPath.*` | The group path: its steps of the session's path, the group's relay, the 6d probe; embeds `CallHopArmingPorts` / `CallHopPathSeatPorts`; projects into owned Workflow (V046/V048) |
| `modules/calls/hub/CallHopPathHostPorts.h` | CallDevice→Topology HostPorts (V046); Topology projects migrate subset to Workflow |
| `modules/live/hub/LiveHopRelayDeps.h` | `LiveHopRelayDeps` (hop pick wiring); includes the neutral ports below |
| pp-cpp-mesh `reach/MeshReachPorts.h` | `IDialRegistry` + `PeerSessionDialRegistry`, `ICircuitHopReach` (link / service reach — [media-client-layers L008](../../projects/media-client-layers/DECISIONS.md)) |
| pp-cpp-mesh `l4/media_relay/client/IMediaRelayClient.h`, `media_plane/MediaRelayAttach.*` | `media_relay` client surface; `AttachToMediaRelayAsync` = service reach → quote → quote gate → AcceptAndAttach, shared by the group joiner and broadcast, whose requests live builds one way (`ToMediaRelayAttachRequest`) |
| `modules/calls/ICallMediaKeyStore.*` | Epoch key slots (the port) and their wrap for a peer; SQLite: the app's storage |
| `modules/calls/CallMediaKeyExchange.*` | Epoch keys between the peers (mint, wrap, send, take in) |
| `modules/calls/hub/CallInitiationBilling.*` | A call's price on its invite and accept: asks `ICallBilling`, and writes and reads the messages' fields. The rules and the book are pricing's (`InitiationOffers`), bound by `calls_binding` |
| pp-cpp-core `core/people/PeerAccountBook.*` | Mesh PeerId ↔ account learned from invite / accept (in memory, written back onto the contact); the device asks it for stream ids and dial keys |
| pp-cpp-mesh `reach/PeerMediaRelayCaps.h` | Which mesh peers advertised media_relay (V030), from their caps ads |
| pp-cpp-mesh `reach/SignalingPunchExchange.*`, `CircuitR1Hint.h` | H012 punch over a signaling carrier (offer / answer epochs, bursts); H011 R1 hint (kept until a carrier exists) — carrier-agnostic |
| `modules/calls/hub/CallReachSignals.*` | Call-control as their carrier to the active call's peer, plus the K005 caps update; the session manager routes the inbound types to it |
| `modules/live/hub/LiveHopRanking.*` | Media hops ranked (contacts ∪ directory ∪ DHT ∪ seeds, V030 ads, dialable), hop scope / LAN confirmation for the call's peers — shared by Topology, SoftMigrate and planning |
| `modules/live/hub/LiveHopPick.*` | A session's hop pick: the relays ranked for an ask (scope, LAN, prefer-local, the named or planned hop first), walked in order (register, circuit reach, skips), each attach asked of the product; the hop that holds, each failure, or a stale stop |
| `modules/live/hub/LiveHopPlanning.*` | V050: planned hop at StartCall, invitee probes while ringing, accept reports, join resolution (keep / one adjustment / refuse), hop-hint member filter |
| `modules/live/LivePathMobility.*` | k6: this device's mobility class (attachment, rebinds, override, timed re-evaluation) and each call peer's → the call's path policy; the stack reacts to a flip (caps update + re-plan) |
| `modules/calls/CallScreen.*` | The screen model and `DecideInCallStatus` (the in-call status line, pure) |
| pp-cpp-media's `media/MediaEngine.*` | Opus/H264/SDL capture; libp2p/SFU packet transport |
| `modules/live/LiveAdaptation.*` | V024 + `LiveTopology` |
| `modules/calls/ICallSessionStore.*`, `ICallSessionReader.h` | Sessions, participants, invites (the port, and its read side; `CallStores` hands both to `CallStack`); SQLite: the app's storage |
| `modules/calls/CallSessionQueries.*` | What a call's rows say (who is in it, who is awaited, sticky initiator, our unanswered call to a peer, a peer still to answer our 1:1); a peer's roster applied (our own row never overridden, no resurrection, no demotion) |
| `modules/calls/CallSummaryLogic.*` | The history entry a device writes when a call ends (who reports, answered / outcome, talk time, local only) |
| `modules/calls/CallSessionLogic.*` | Pure transitions / expiry / coordinator pick / roster join stamps and co-invitees |
| `modules/calls/SoftMigrateLogic.*` | Pure who-picks (the owner), the arming gate (1:1 stays Direct), a re-pick while on a hop, what a failed pick tells the user |
| `modules/calls/CallHopAttachLogic.*` | Pure attach-wait / fan-out / hop-hint |
| `modules/live/LivePairPathLogic.*` | Pure 1:1-path decisions: connect health, a failed carrier, network change, when to try for a direct link / keep a relayed standby and their backoff |
| `modules/live/LivePairSessionTypes.h`, `LivePairSessionLogic.*`, `LiveBundleLogic.*` | The 1:1 media session's vocabulary (phases, events, link kind, connect params) and its pure decisions (phase table, glare, bundle hello / close, failover, retiring a left path) |
| `modules/live/LiveControlCodec.*` | The 1:1 call-media control channel's wire messages (hello, migrate / path_add and acks, path release, heartbeat, bye) |
| `modules/live/LiveMediaClaim.*` | V036: the exclusive media bind — holder, epoch, teardown hooks |
| `modules/live/LiveRole.*`, `domain/transport/LiveRelayAttach.*` | A live session's roles (`LiveRole`) and the seat one asks a media relay for (`MakeLiveRelaySeatRequest`: session id = auth, the product's rates, 0 in the direction the role does not use); the mesh's attach request of it at a hop (`ToMediaRelayAttachRequest`). A group call's hop attach is a publisher and subscriber |
| `modules/live/LiveMobility.*`, `LivePathPolicy.*`, `modules/calls/hub/CallLivePolicy.*` | k6: the mobility classifier and its wire / CLI words; the pair's path policy (live's `LivePathPolicy`), which calls decide from the two classes (`DecideCallPathPolicy`, K013, K015, beside `CallLivePolicy`) |
| `modules/live/LiveSessionPath.*` | LS009 machine 2: the session's path (states, transport, relay take, epoch) and its pure step `DecidePathStep` |
| `modules/calls/CallMediaStatusLogic.h` | The call's Status and take, projected from its pick and the session's path (`CallMediaStatusOf`, `CallMediaTakeOf`) |
| `modules/live/LivePlannerSelectLogic.h`, `LiveTxOnlyEscalation.h`, `SeedParkOutcome.h` | The N→path pick (V050); the TX-only escalation; a seed park that timed out |
| `modules/calls/CallMediaError.h`, `CallMediaErrorText.*` | The call screen's error kinds (`CallMediaErrorKind`) and the `call.error.*` keys transport text maps to (calls' since live-sessions S5; calls' own notices carry their key) |
| `modules/calls/CallLiveSignalWire.*`, `feature/calls/CallLiveSignals.*` | Calls' wire for live's signals (live-sessions S5): each `LiveSignal` as its `call_*` message, byte for byte; the carrier a group path sends through (fan-out to the joined roster, or to each one named) |
| `modules/live/hub/LiveRelayPath.*`, `LiveEvents.h`, `ILiveSignals.h`, `lib/live/LiveSignal.h`, `LiveErrorCode.h` | Live's side of a group call's hop (live-sessions S5): the streams the seat carries and the participants' liveness tick, its findings as `LiveEvent`s with `LiveErrorCode`s; the signals port and its neutral signals |
| `modules/calls/CallHopJoinLogic.*` | Pure group-path decisions as people join: which call the hop serves, our accept / a peer's accept / the roster's joined count, an inbound attach on a 1:1, a joiner's hop failure |
| `modules/calls/CallControlCodec.*` | Wire JSON for call controls |
| `modules/calls/CallGuests.*` | V062: guests in a group's call — who may bring one, whose roster entry is taken, what a `call_remove` is taken as and whose removal is taken (`TakesRemovalFrom`, MC007 6), the Guest label, who is offered "Add {name} to the group" (pure, over `CallGroupStanding`) |
| `modules/calls/CallRemovedSet.*` | MC007: a call's removed set — a counter per identity, merged by the larger, the next removal and lift, the bound (pure) |
| `modules/live/hub/LiveMediaHopRank.*` | Contact∪seed hop rank / ExcludeSelfHop |
| pp-cpp-mesh `mesh/reach/relays/` | The hop list, the relay-set rules, the node reputation |
| pp-cpp-mesh `l4/media_relay/serve/MediaRelayServer.*` | Blind SFU |

The app's files (presenters, GUI, platform) are not listed here.

---

## Related docs

| Doc | Use when |
|-----|----------|
| [projects/p2p-av-calls/DESIGN.md](../../projects/p2p-av-calls/DESIGN.md) | Product design + entity model |
| [projects/p2p-av-calls/DECISIONS.md](../../projects/p2p-av-calls/DECISIONS.md) | V014–V033 ADRs |
| [projects/p2p-av-calls/SESSION_MACHINES.md](../../projects/p2p-av-calls/SESSION_MACHINES.md) | Transport session SM design (call-media; V033) |
