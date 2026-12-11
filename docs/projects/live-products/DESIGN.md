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

It owns what `CallStack` owns today without calls: the `MediaEngine` and its `MediaEngineAdapter`, and the media
plane over the hub's `MeshConnectivity` and `MeshMediaRelay` (today's `CallMediaPlane`, which carries nothing of
calls but its name: it becomes `LiveMediaPlane`, LS003). Its parts run on `kMediaSessionsOwner` through the
product's runner (LS006).

A product then makes one `LiveSession(spec, host.Engine(), policy, signals, host.Device(), outbox)` per session,
admits participants, and either connects a pair or takes a seat. Calls builds `CallStack` on a `LiveHost`. Nothing
else is exposed: legs, seats, the frame channel, the key ring and the path machine stay behind the session.

## Signals inside the session (P2)

`LiveInBandSignals` is an `ILiveSignals` that sends live's signals on data channel 15, reserved for it (a product's
own channels are 0–14):

- **Codec.** One message per signal: `[kind u8][to: participant id, empty for everyone][body]`, the body as the
  signal's fields (LS's byte pins style, little-endian, versioned by kind). The data track seals each message with
  the session's key (TC009). The message's lifetime is the signal's: 3 s for a seat notice, 15 s for a key copy.
- **Addressed signals.** The data track has no addressee, so a signal for one participant goes to everyone and names
  them. A key copy is sealed for its participant alone (§ Keys).
- **Inbound.** The session's own data events on channel 15 become `LiveSession::OnSignal(from, signal)`. The product
  never sees them.
- **No path, no signals.** A session that signals in band starts on the relay seat its product names: the product
  gives `TakeSeat` the relay it got with the session (a link, say). Moving to a pair (`MayMigrate(RelayToPair)`,
  punching through the seat's signals) is open question 2.

A session takes either the product's `ILiveSignals` (calls) or `LiveInBandSignals`. They are not mixed in one
session.

## Keys by epoch (P3)

`LiveKeyEpochs`, part of the session, replaces `CallMediaKeyExchange`'s mechanism and the epoch coordinator:

- **The first key.** Minted on the device that starts the session (`LiveSessionSpec::starts`), or installed by the
  product (`InstallKey`, as today) when the key came with the session.
- **On a leave.** `Remove(who, why)` asks `ILivePolicy::RotateOnLeave(session)`. If it says yes, the minter is the
  smallest identity among those left (V002/V003). Only the minter mints the next epoch, sends a `LiveKeyCopy {epoch,
  key}` to each remaining participant (resent at 2, 6 and 15 s until they are heard on it) and seals with it once V068
  says the others hold it. Everyone installs what they receive into the ring, as now.
- **Storage.** `ILiveKeyStore` (load and save an epoch's key for a session) is filled by the product. Calls fills it
  with its `ICallMediaKeyStore` rows, unchanged. A product that keeps nothing across restarts fills it in memory.
- **Privacy of a copy.** The carrier keeps a copy private. Calls' control lane is end-to-end per device. In band, the
  copy's body is `MediaKeyWrap` under the pairwise key of the minter's and the participant's identities, with label
  `live-key-copy`.
- **Policy.** Calls: rotate on every leave (today). A Tree session: never (LS001's "broadcast keeps one key per
  show"). A product with one key for the whole session: never.

## The group's relay (P4)

`LiveGroupRelay`, part of the session, holds LS009's machine 4 and the move from a pair:

- **The owner** is the earliest joined participant still in (LS009). When it leaves, the next earliest takes over and
  continues from the latest version.
- **A move** is `{version, relay}`, sent as `LiveRelayMove` to everyone. A member takes the newest version it has seen
  and ignores older ones, as `call_group_relay` does today.
- **Choosing.** The owner walks `ILivePolicy::RelayCandidates` (best first: the product's ranking), retries as calls'
  retry budget does today, and moves on a seat's loss when policy allows (`MayMigrate(RelayMove)`).
- **From a pair.** When the product admits the third participant and `MayMigrate(PairToRelay)` allows, the earliest
  joined starts the move (today's `SoftMigrateLogic`). The 2 → 3 hand-off is the path machine's, unchanged.
- **Calls' side.** `CallHopPath` keeps who picks among its candidates (V054's ranking, V035, V050's planned hop),
  guests and refusals, and when a group forms. It answers `RelayCandidates` and maps `LiveRelayMove` to
  `call_group_relay`.

## What calls keeps

Invites, ringing, `LiveCall` and its rows, the roster and guests (V062), summaries, billing, its relay ranking (V054,
V035) and planned hop (V050), its key rows (behind `ILiveKeyStore`), its words, and its whole wire. It stops holding
the key mechanism, machine 4 and the pair-to-seat starter, and builds its stack on `LiveHost`.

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
with `LiveInBandSignals` and no calls. Its scenarios: three nodes join one session by its relay and key, exchange data
on a channel, one leaves (the key rotates when policy says so), and the relay's owner leaves (the next takes over).
It is the gate for P2–P4 on real sockets, beside calls' C1–C10.

## Status lines that change on acceptance

- **LS001**, *Settled with it*: "the products mint and send keys … live holds the ring and V068's hold" gains
  "amended by LP003: live mints and rotates by policy; the products store keys and carry the copies".
- **LS009**, decision 1: "The group's relay is calls' per group call" gains "amended by LP004: live's, per session;
  the candidates and their ranking stay the product's".
- **live-sessions DESIGN § What the product and the UI see** and **§ What stays product**: calls' list loses key
  minting, distribution and rotation, the group relay's owner and the pair-to-seat starter.
- **live-sessions README**: Scope gains "a product outside this repo (live-products)".

## Open questions (Hongwei), with the default taken if none

1. **The reserved channel.** Default: data channel 15 for live's signals. Or a separate kind of channel for signals
   (a mesh-types change).
2. **Pairs for in-band sessions.** Default: not in P2. An in-band session stays on its relay seat; moving to a pair
   (punching through the seat's signals) is a later step if a product asks for it.
3. **Paying for the seat.** Default: a product's `QuoteGate` decides, as calls' does. Live adds nothing for payment.
   A product without payment takes only seats offered free, such as on its own node.
4. **Order.** Default: P1 and P2 first, since they open the engine and change nothing in calls. Then P3 and P4, each
   moving one rule out of calls. P5 tidies.
