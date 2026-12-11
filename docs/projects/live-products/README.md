# Live products

**Status:** Accepted (Hongwei, 2026-12-11); the build is the S5e session's (comms changes by default). Today: [CURRENT_STATE.md](CURRENT_STATE.md)  
**Owner:** Hongwei + agents  
**Stable refs:** [live-sessions](../live-sessions/), the `live` capability's [docs](../../../modules/live/docs/README.md),
[CALLS.md](../../architecture/CALLS.md)

## One-line goal

A product outside this repository builds on the live-session engine the way calls does. Live exposes the session
for that, and takes over what every live product with members needs: keys by epoch, the group's relay, and signals
that can travel inside the session itself. Calls moves onto those parts and keeps its wire.

## Why

- **The engine is shut.** [LS001](../live-sessions/DECISIONS.md#ls001--one-live-session-engine-in-live-by-composition-policy-stays-per-product)
  and [LS007](../live-sessions/DECISIONS.md#ls007--session-and-participants-the-only-things-a-product-and-its-ui-see)
  made one engine for every product, but `modules/live/interface.txt` lists neither `LiveSession` nor its ports, so
  only code in this repo can make a session. A broadcast built outside this repo already works around that, with
  its own attach and keys.
- **Calls holds parts that are not about calls.** Minting and rotating keys by epoch, who owns the group's relay and
  how a move is numbered and handed over, and who starts the move from a pair to a relay seat are rules any live
  product with members needs. Today they are written in call terms and reached through calls' control lane.
- **Not every product has a control lane.** One whose members join by a link (the session, its relay and its key
  handed over out of band) has no conversation and no delivery to carry signals. The session it joins can carry them.

## Scope

| In | Out |
|----|-----|
| The surface a product outside this repo composes: the session, its participants, views, events, ports, the data track, and a host that builds the engine | What a product means: invites, ringing, rosters and guests, links and their format, billing, words |
| Signals carried in the session for a product without a control lane | Any change to calls' wire: `call_*` stays as it is (LS003) |
| Keys by epoch in live: mint, rotate on leave, the hold (V068), a copy per participant | Which relays a product offers and how it ranks them (calls' V054 ranking stays calls') |
| The group's relay in live: its owner, numbered moves, the hand-over | Paying for a relay seat (a product's quote gate decides) |
| Calls on those parts, one step at a time, behaviour and wire unchanged | Broadcast's own adoption of the engine ([live-sessions S6](../live-sessions/PHASES.md#s6--broadcast-adopts-the-engine-after-the-lab-confirms)) |

## Documents

| File | Purpose |
|------|---------|
| [DESIGN.md](DESIGN.md) | The surface, the host, in-session signals, key epochs, the group's relay, what calls keeps, wire, open questions |
| [DECISIONS.md](DECISIONS.md) | LP001–LP005 (proposed), with what each amends |
| [PHASES.md](PHASES.md) | P1–P5, one PR each, with the gates |
| [CURRENT_STATE.md](CURRENT_STATE.md) | Where it is now |

## Related

| Where | What |
|-------|------|
| [live-sessions](../live-sessions/) | LS001 (the engine; its settled question 1 is amended), LS003, LS006, LS007, LS009 (machine 4 is amended) |
| [p2p-av-calls](../p2p-av-calls/) | V002, V003, V068 (key rotation), V050, V054, V035 (who picks the relay) |
| [media-client-layers](../media-client-layers/) | L002 (the neutrality litmus), L013 (a viewer's key from the publisher) |
| [comms-lab](../comms-lab/) | The lab that gates each step, and a scenario for a product without calls |
| pp-specs `programs/traffic-classes` | TC009: the data track the in-session signals ride |
