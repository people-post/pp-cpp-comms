# Live products — design

Decisions: [DECISIONS.md](DECISIONS.md) (LP001–LP005, proposed). The engine this builds on:
[live-sessions DESIGN](../live-sessions/DESIGN.md) (LS001–LS009). Vocabulary stays neutral (L002's litmus): no
*call*, *roster*, *guest*, *program*, *ticket* or *link* in live.

## Where we are

- **The engine is in live, the surface is not public.** `LiveSession` routes its participants, its path machine
  (LS009 machine 2) and its data track (TC009). A product composes it, fills `ILivePolicy` and `ILiveSignals`, and
  reads `live_event`s (LS007). `modules/live/interface.txt` lists `LiveRole`, `LiveBundleLogic`, `MediaKeyWrap`,
  `LiveRelayAttach` and `LiveAdaptation` for apps, and `LiveDevice`, `LiveMobility` and three transport headers for
  composition. A product outside this repo cannot make a session.
- **Calls builds the engine.** `CallStack` builds the media engine and its adapter, `CallMediaPlane` and the
  `kMediaSessionsOwner` runner, and lends `LiveDevice`. Only part of that is calls'.
- **Calls holds three rules that are not calls'.** Keys by epoch (`CallMediaKeyExchange`, 219 lines; the epoch
  coordinator and the resends in `CallSessionWorkflow`, about 100). The group's relay (LS009 machine 4: in
  `CallHopPath`, with `CallGroupRelay`, 95). Who starts the move from a pair to a seat (`SoftMigrateLogic`, 253).
- **Signals need a control lane.** Calls maps `LiveSignal`s to `call_*` messages on delivery's control lane, one
  end-to-end copy per device.

## The surface (P1)

What a product outside this repo includes, all already built and named by LS007, LS009 and TC009:

| Interface list | Headers |
|---|---|
| `[app]` (kept) | `LiveRole.h`, `LiveBundleLogic.h`, `MediaKeyWrap.h`, `transport/LiveRelayAttach.h`, `LiveAdaptation.h` |
| `[app]` (added) | `hub/LiveSession.h` (the session, `LiveSessionSpec`), `hub/LiveParticipant.h` and the views, `hub/LiveEvents.h`, `ILivePolicy.h`, `ILiveSignals.h`, `lib/live/LiveSignal.h`, `lib/live/LiveIds.h`, `LiveDataTrack.h` (the data track's limits and types) |
| `[composition]` (added) | `hub/LiveHost.h` |

`LiveHost` is what every product builds once per device and what `CallStack` builds today, without calls:

```cpp
class LiveHost {                         // sketch; composition; one per device; owner thread kMediaSessionsOwner
public:
  struct Deps {                          // the app's glue, as CallStackDeps brings it today
    std::function<mesh::MeshHost*()> mesh;            // null before the mesh starts
    std::function<std::shared_ptr<const MeshConfig>()> mesh_config;
    LiveDevice* live_device = nullptr;   // lent by the app (LS006); null: the host builds its own
  };
  explicit LiveHost(Deps);
  MediaEngine& Engine();                 // today's call_media_engine_, with its MediaEngineAdapter
  IMediaSessionEngine& SessionEngine();  // what a LiveSession takes
  LiveDevice& Device();                  // one relay client session per host (L013)
};
```

It owns what `CallStack` owns today without calls: the `MediaEngine` and its `MediaEngineAdapter`, and the neutral
part of the media plane. `CallMediaPlane` is not neutral as a whole: it includes calls' session and key stores and
builds calls' path and hop-ranking inputs (directory, DHT and seed nodes, node reputation, relay caps). Its neutral
part, `LivePathsTransport` on the connectivity's live paths and the listen addresses, goes to the host; the rest stays
calls' and is handed to `CallStack`'s paths as today. Its parts run on `kMediaSessionsOwner` through the product's
runner (LS006).

**The doorway routes by session.** A device has one inbound handler per protocol, and the pair transport speaks
`/pp/realtime/1.0.0` with calls' channel policies, which released apps open. `LiveDoorway`'s ports are calls' today
(`session_open` reads calls' rows, `takes_pair` calls' path, `load_key` calls' key store). With `LiveHost` a product
registers each session it makes (`LiveHost::Register(session id, ILiveDoorwayAnswers&)`), and the doorway routes a
hello by its session id to the product that owns it; an unknown session is refused as now. `Register` refuses an id
already registered, and session ids are namespaced per product (calls' are `call:…`), so a hello naming one
product's session never reaches another's. One protocol stays, the
wire is unchanged, and calls is the first registrant (open question 5).

A product then makes one `LiveSession(spec, host.Engine(), policy, signals, host.Device(), outbox)` per session,
admits participants, and either connects a pair or takes a seat. Calls builds `CallStack` on a `LiveHost`. Nothing
else is exposed: legs, seats, the frame channel, the key ring and the path machine stay behind the session.

**As built in P1** (2026-12-11): `LiveHost` takes the engine lent (`Deps::engine`; none: `LiveNoMediaEngine`), not a
`MediaEngine` it owns — live builds headless (LS005), so the product that has media builds its engine and lends its
session port. The device is lent per `UseDevice` / `ReleaseDevice`, following the stack's sessions. The doorway routes
by a product's **namespace** (`Register("call:", ports)`), not per session, so calls answers as before for every call
id, including one admitted before its media.

## Signals inside the session (P2)

`LiveInBand` (`hub/LiveInBand.h`; built 2026-12-11) is an `ILiveSignals` that sends live's signals on data channel 15,
reserved for it (a product's own channels are 0–14; `SendData` refuses 15). A product starts it with
`LiveSession::StartInBand(LiveInBandSpec, seated)`: this device's id and ML-DSA secret key, the relay seat and session
key its link names, and the device's relay ports.

- **Codec** (`LiveSignalCodec`). One message per signal: `[kind u8][number u32][to: u8 length, participant id, empty
  for everyone][body: u16 length, the signal's fields][signature]`, little-endian, versioned by kind, pinned as LS's
  byte pins are. Kinds in band: seat notice 1, seat trouble 2, refusal 3, keyframe wanted 4, caps 5, and joining's
  join ask 6 (`[u16 length][note]`, at most 256 bytes) and join refused 7 (its reason cut to 64 bytes); the identity
  key 8 is the one unsigned message, `[8][u8 length, id][u16 length, the 1952-byte ML-DSA-65 public key]`
  (§ Joining in band). The data track seals each message with the session's key (TC009). The message's lifetime is
  the signal's: 3 s for a seat notice or a keyframe wanted, 15 s for the others (and a key copy, P3).
- **Addressed signals.** The data track has no addressee, so a signal for one participant goes to everyone and names
  them; the others read it and leave it. A key copy is sealed for its participant alone (§ Keys).
- **Who sent it.** The session's key seals for every member, so any member (a leaver too, until the rotation lands)
  could forge a signal. Calls' control lane authenticates the sending device; in band, every signal carries its
  sender's signature by its device key (ML-DSA-65), checked against the identity key the participant was admitted
  with (`LiveSession::SetIdentityKey`; § Keys). The sender is the participant whose stream carried the message. One
  signature serves every reader, where a pairwise MAC would need a copy per member, and signals are rare. A signal
  only one participant may send is taken only from them: a seat notice only for its sender's own stream, a refusal
  and the owner's `LiveRelayMove` only from the group's owner (P4; until then none is taken).
- **No replay.** The signed bytes are `live-signal|`, the session id, `|`, and the message without its signature, so
  a signature from another session does not verify. Each signal carries its own number: a key copy its epoch, a
  relay move its version, every other kind a number per sender and kind, above the last it sent and at least the
  wall clock's seconds (a device that restarts goes on above what the others took). A reader takes a number only
  above the last it took from that sender for that kind, so an old signal replayed is dropped; `Remove` starts the
  count over for a participant who comes back.
- **It fits.** TC009's message is at most 4096 bytes (`kLiveDataMaxMessageBytes`; the track's lifetime field is
  outside it). An ML-DSA-65 signature is 3309 bytes. The fixed fields are 1 + 4 + 1 + 51 (an account id, the longest
  addressee) + 2 = 59 bytes. That leaves 728 bytes for a signal's body. The largest bodies in band: a relay move
  (version 4, the relay's PeerId about 52, at most 4 multiaddrs of at most 128 bytes each with their lengths, about
  580), a seat trouble (about 270 with at most 4 reachable peers and its error cut to 64 bytes), a seat notice (about
  190), a key copy (epoch 4 and `MediaKeyWrap`'s 96 bytes). A punch and "gave up reaching" are not sent in band (open
  question 2). Address lists are capped at those numbers, and a body over 728 bytes is refused when sent (a pinned
  test holds each kind's largest).
- **Identity is trust on first use.** For a product joined by a link, a joiner's first signal asserts its own
  identity key, so whoever holds the link can claim any id: the link is the capability, and a product that needs
  real identities binds them itself (by its own accounts or contacts). The session refuses a second, different key
  for an id it has already admitted, so nobody takes over an admitted participant by announcing again.
- **Resends.** None: the data track is bounded-reliable and repairs (TC009). A signal not delivered within its
  lifetime is reported as lost, as any data is.
- **Inbound.** The session's own data events on channel 15 become `LiveSession::OnSignal(from, signal)`; the product
  never sees the messages. The session acts on its own (a seat notice, a keyframe asked of it), and the rest go up as
  `live_event::Signal{from, signal}`. The seat's timers and the messages that come are the session's work, handed to
  the product as `live_event::Work` for it to give back to `LiveSession::Run` on the owner (the session stays passive).
- **No path, no signals.** A session that signals in band starts on the relay seat its product names: `StartInBand`
  takes the seat the link carries, as `LiveInBand` is the relay path's host (the session's key, the seat request in
  its role and rates, its publisher stream). Moving to a pair (`MayMigrate(RelayToPair)`, punching through the seat's
  signals) is open question 2.
- **Who is heard.** The relay forwards only the streams a seat subscribes, and a subscriber starts a stream where it
  first hears it. The members the link names, with their identity keys, are subscribed from the seat's first sync;
  one it did not name is heard once the relay announces its stream (§ Joining in band).

### Joining in band

Built 2026-12-12 on the relay's publisher announcements (pp-cpp-mesh 13.5, Hongwei 2026-12-11: the relay announces).

- **Heard from its first.** The seat asks the relay for the session's publishers (`MediaRelayQuoteRequest::publishers`);
  the relay tells it the whole set after the attach and each publisher that joins or leaves. A stream no admitted
  participant publishes is subscribed for channel 15 alone (the frame channel takes nothing else from it), from
  sequence 1 (`LiveDataReceiver::FromFirst`): its first messages went before anyone subscribed it, and the publisher's
  data track repairs them. A sender heard late has only its last 256 asked for; what came before is history, not a
  loss.
- **Asking.** Once seated, and when a publisher joins, a device sends its identity key (unsigned: id and public key)
  and then a join ask signed with it, carrying its product's note (`LiveInBandSpec::join_note`). The publisher events
  queued together (a reattach announces the whole set) cost one introduction. Asking goes both ways: a newcomer asks
  the members, and each member asks the newcomer, who was told of none of them. A member already admitted with its
  key sends nothing new to those who know it: its ask is read and left.
- **Holding a key.** An identity key is held only on the stream computed from the id it names (`StreamIdOf`), for an
  id neither admitted nor refused here, from a stream the relay announced; a second, different key for a held or
  admitted id is refused, as is a 65th held joiner. Its join ask, verified with that key, binds it and goes up once as
  `live_event::JoinAsked{who, note}`. A signed message that came before its key (repairs come out of order) waits,
  at most four a stream, and is read once the key comes. Nothing else from one not admitted is read: it has no seat in
  the session and none of its data is taken.
- **The product decides.** `LiveSession::AdmitJoiner(who)` admits it with the key it asked with and subscribes its
  streams whole; `RefuseJoiner(who, reason)` stops hearing it, sends it a signed refusal addressed to it, and refuses
  its id for the rest of the session. The one refused reads that refusal with the key its refuser introduced itself
  with (`live_event::JoinRefused{by, reason}`). Who may join, and whether a newcomer admits the members it hears ask,
  stay the product's: the link is the capability (*Identity is trust on first use*).
- **Who is still knocking.** `LiveSession::UnaskedJoiners()` counts the streams heard whose join ask has not come
  yet, so a product that decides once everyone has asked (a host starting a match) waits for 0 rather than guessing
  a settle window: an ask comes by repair, a few round trips after the stream is announced. A stream whose id was
  refused here stops counting once its key comes; one that never asks counts until the relay says it left, so the
  product keeps its own deadline. Found with a product outside this repo starting its match the moment it admitted
  its first joiner (2026-12-12).
- **Leaving.** A publisher the relay says left is forgotten here if it was held, not yet decided.
- **A host's own relay.** A link may name the relay of one of its members' devices (a host whose mesh serves, so a
  match on a LAN needs no relay of its own). That device seats on its own relay locally (`AttachAsLocalHop`: no
  quote, no dial); the others seat on it as on any relay. The local seat is told who publishes, as a quote that asked
  is, so the host hears its newcomers ask; repairs go both ways through the relay as for any seat. A relay hosts one
  local seat at a time, so a device hosts one such session; who may seat on it (admission, pricing) is the serving
  mesh's own. Its relay not started: the seat fails as `LocalRelayUnavailable`. Built 2026-12-12, asked for by a
  product outside this repo.

### Heard while idle

Built 2026-12-12, after a product outside this repo found its members taken as gone the moment it started: its
policy left every liveness window at 0, and 0 read as "at once".

- **A window of 0 is off.** `LiveLivenessWindows` (`ILivePolicy::Liveness`) are the product's; each window of 0 turns
  its check off: nobody is quiet, gone, cut off or asleep by it. Calls set every one (V067), so nothing changes there.
- **Any fresh frame says its sender is there.** A data frame that opens and is newer than the last from its sender
  (`PublisherFrameFreshness`, as for media) moves that participant's clock, on the relay seat and on a pair alike.
  Its message still goes only to the data plane.
- **One keepalive rule for every session.** A session that has sent nothing at all — no media frame, no data — for
  `LiveKeepaliveMs(windows)` (a third of the quiet window, else of the gone window; none when both are off) sends an
  empty message on live's signal channel (15). Its frame is heard like any other; the empty message is no signal and
  is read by nobody. There is no separate setting: the interval follows the windows the others judge the session by.
  Calls' audio (a frame every 40 ms, silence too) never leaves a call idle that long, so a call sends none; an idle
  data-only session sends one small frame per interval. The transport's own keepalives (the mesh's and Amp's) are
  another layer, keeping a link open, and stay as they are.

## Keys by epoch (P3)

`LiveKeyEpochs`, part of the session, replaces `CallMediaKeyExchange`'s mechanism and the epoch coordinator:

- **The first key.** Minted on the device that starts the session (`LiveSessionSpec::starts`), or installed by the
  product (`InstallKey`, as today) when the key came with the session.
- **Participants carry their identity key.** `Admit` takes `LiveParticipantSpec {id, role, join order, identity
  key}`. Where the product gets the key is its own: calls from its rows; a product joined by a link from the link
  (the host's) and from each joiner's first in-band signal, which carries its key and its signature and which the
  product admits or not.
- **On a leave.** `Remove(who, why)` asks `ILivePolicy::RotateOnLeave(session)`. If it says yes, one device mints the
  next epoch, sends a `LiveKeyCopy {epoch, key}` to each remaining participant and seals with it once V068 says the
  others hold it. Everyone installs what they receive into the ring, as now.
- **The minter is the group's owner rule.** LS009 change 5 chose one owner rule, the earliest joined, for the relay
  and the keys; keys keep the smallest identity (V002/V003) only while released apps that expect it are in range.
  `LiveKeyEpochs` and `LiveGroupRelay` share one rule function, with that pending switch in it, so they end on one rule.
- **Who still needs a copy is the session's; the schedule is the carrier's.** Today's resends are blind (at 2, 6 and
  15 s to every joined remote: `call_media_key` has no ack). The session already sees each participant's stream open
  under the new epoch (V068's `NoteOpened`), so it stops resending to a participant once it has. The schedule is a
  policy value of the carrier's reliability: calls keeps 2, 6 and 15 s; in band needs none (TC009 repairs). The wire
  is unchanged.
- **Storage.** `ILiveKeyStore` (load and save an epoch's key for a session) is filled by the product. Calls fills it
  with its `ICallMediaKeyStore` rows, unchanged. A product that keeps nothing across restarts fills it in memory.
- **Privacy of a copy.** The carrier keeps a copy private. Calls' control lane is end-to-end per device. In band, the
  copy's body is `MediaKeyWrap` under the pairwise key of the minter's and the participant's identity keys, with
  label `live-key-copy`.
- **Policy.** Calls: rotate on every leave (today). A Tree session: never (LS001's "broadcast keeps one key per
  show"). A product with one key for the whole session: never.

## The group's relay (P4)

`LiveGroupRelay`, part of the session, holds LS009's machine 4 with everything it depends on today, so that the fact
is not split across live and calls again:

- **The session knows it is a group, and the join order.** `LiveSessionSpec` gains `group` (calls' `IsGroupCall`: a
  call from a group, or more than two offered), and `Admit` carries the join order. The join order is exactly what
  the product's records say, written in the same owner step (LS007's rule): calls' order is its rows' `joined_at`,
  and K014's re-accept after a lost leave keeps its old stamp, so the two owners never disagree during the bye's
  5 s grace.
- **Pair or relay is a projection of the path.** Today calls' pick (LiveCall, change 8) comes from its joined count.
  With the session starting the move from a pair, the pick follows the path: `NoteSessionPath` already turns a relay
  in play into Hop for good. Calls reads the pick; it no longer decides it.
- **The owner** is the earliest joined participant still in. **A move** is `{version, relay}`, sent as
  `LiveRelayMove` and taken only from the owner. The session records every owner move whatever its local count;
  calls' gate that drops one today (`ExpectsInboundSfuAttach`) does not come along.
- **A failed pair in a group waits for the relay.** Today's amendment (2026-12-11) is two hand-written places
  (`CallDevice::OnDirectMediaFailed`, `CallHopPath::WaitForGroupRelay`); in the session it is one rule of the path's
  step table: a failed pair with the `group` fact goes to waiting for the relay, and a recorded owner move is taken.
- **The owner gone with its relay** (S5e 6d): the seat counts as lost with its window from the owner's last frame
  (the seat-lost-after-quiet rule is live's already, `DecidePathStep`); then the session probes the owner and one
  other member within `kOwnerProbeBudgetMs` (15 s, racing the circuit) and hands over. The probe needs reach, which
  is the product's: a new port, `ILiveReach::ReachPeer`, which calls fills with `PeerReachCoordinator`.
- **The session runs the takes.** The owner's take start moves into the session with its tickets (today
  `CallHopPath`'s `BeginTake`/`EndTake`, `TakeGroupRelay`, and the parked notice that overtook a leave);
  `LiveRelayPath` is already its executor. If live decided a move and calls ran the take, every move would cross the
  boundary twice. This is the code S5e left in calls on purpose (CALLS § What is left).
- **Choosing.** The owner walks `ILivePolicy::RelayCandidates` (best first: the product's ranking) and retries as
  calls' retry budget does today.
- **Calls' side.** `CallHopPath` keeps the candidates and their ranking (V054, V035, V050's planned hop), guests and
  refusals (V062), and admission, all as `ILivePolicy` answers. It maps `LiveRelayMove` to `call_group_relay`.

## What calls keeps

Invites, ringing, `LiveCall` and its rows, the roster and guests (V062), summaries, billing, its relay ranking (V054,
V035) and planned hop (V050), its key rows (behind `ILiveKeyStore`), its peer reach (behind `ILiveReach`), the
media plane's ranking inputs, its words, and its whole wire. It stops holding the key mechanism, machine 4 with its
takes and probe, and the pick of pair or relay; it builds its stack on `LiveHost` and registers its sessions with the
doorway.

## Wire

Calls' wire is unchanged (LP005, LS003). Each new live signal maps to what calls sends today:

| Signal | Calls' wire (unchanged) | In band (channel 15) |
|---|---|---|
| the existing `LiveSignal`s | as [live-sessions § Wire](../live-sessions/DESIGN.md#wire) | their codec |
| `LiveKeyCopy` | `call_media_key` | the copy wrapped for its participant |
| `LiveRelayMove` | `call_group_relay` | the move |

In band is new bytes, used only by sessions that choose it. No released app joins such a session, so it needs no
compatibility item. Calls never uses it.

## A lab scenario without calls

The comms lab ([CL001–CL004](../comms-lab/DECISIONS.md)) gains a lab node that builds a `LiveHost` and a session
with `LiveInBand` and no calls (`pp-comms-lab-node --live`, built with P2). P2's scenarios: three nodes take one
session's seat by its relay and key and exchange data and signals (C11), one forges a signal (C12), one replays one
(C13); joining in band adds a newcomer the link did not name, admitted by one and refused by another (C14). P3 and
P4 add: one leaves (the key rotates when policy says so), and the relay's owner leaves (the next takes
over). It is the gate for P2–P4 on real sockets, beside calls' C1–C10.

## Status lines that change on acceptance

- **LS001**, *Settled with it*: "the products mint and send keys … live holds the ring and V068's hold" gains
  "amended by LP003: live mints and rotates by policy; the products store keys and carry the copies".
- **LS009**, decision 1: "The group's relay is calls' per group call" gains "amended by LP004: live's, per session;
  the candidates and their ranking stay the product's".
- **live-sessions DESIGN § What the product and the UI see**, **§ What calls keeps** and **§ What stays product**:
  calls' list loses key minting, distribution and rotation, the group relay's owner, its takes and probe, the pick of
  pair or relay, and the pair-to-seat starter.
- **live-sessions README**: Scope gains "a product outside this repo (live-products)".

## Open questions (Hongwei), with the default taken if none

Settled 2026-12-11: Hongwei accepted the design, each question on its default.

1. **The reserved channel.** Default: data channel 15 for live's signals. Or a separate kind of channel for signals
   (a mesh-types change).
2. **Pairs for in-band sessions.** Default: not in P2. An in-band session stays on its relay seat; moving to a pair
   (punching through the seat's signals) is a later step if a product asks for it.
3. **Paying for the seat.** Default: a product's `QuoteGate` decides, as calls' does. Live adds nothing for payment.
   A product without payment takes only seats offered free, such as on its own node.
4. **Order.** Default: P1 and P2 first, since they open the engine and change nothing in calls. Then P3 (keys,
   self-contained) before P4 (the group's relay, where the races are). P5 tidies.
5. **A second product on the device.** Default: one protocol, and the doorway routes a hello by session id to the
   product that registered the session. Or each product its own protocol id and transport (a second inbound handler,
   new bytes on the wire).
