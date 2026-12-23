# Calls through live — current state

**Updated:** 2026-12-23
**Phase:** C0 done (the design merged, 2026-12-23). C1 in progress on this branch: the unused includes off `[calls]`,
`LiveClock`, `LiveRelayQuote`, the reach signals, the network change and the sender instance are built; the pair path
owning its reach and the relay path building its own attach request are next. Every release of this project is tagged
only after the app's `main` has built against its candidate.

Ordering: [PHASES.md](PHASES.md). Why: [DECISIONS.md](DECISIONS.md).

## What C1 changed in the design

- **`LiveRelayCandidate` stays an alias until C2.** Nothing in live reads a candidate: calls rank them and calls'
  hop path reads them back through `ILivePolicy::RelayCandidates`. With the hop service in live (C2) the ranking is
  live's own and the candidates leave the product's port; a struct now would be converted twice for nothing.
- **The sender instance is a function, `NewLiveSenderInstance()`** (hub/LiveSenderInstance.h, no mesh include), not a
  member of `LiveFrameChannel`: the pair path asks for it, and the frame channel is the relay seat's.
- **The mesh's values convert in one place,** hub/LiveMeshValues: the quote and the gate, the punch signal, the
  network change.

## Settled in review

- The mesh side read by its owner: no mesh change; all five of step 3's inherited choices can be kept; a relay serving
  hops decodes the frame header, so the frame stays out of comms.
- One `LiveMeshNetwork` per connectivity in every build; its teardown and order; the network change's order and
  threads (DESIGN § Where the mesh is wired; CT003).
- "Who can call me" is one records word (CT006); the clock is live's own interface (CT002).

## Open

1. **Signatures** of live's words: C1's.
2. **The media frame's home** after step 3: the mesh proper or its vocabulary repository (step 3's choice).
3. **Pricing.** The known point where a pricing need comes first is a relay quote's price: a paid media relay
   (pp-specs' bank program). If pricing needs the price in its own words, or opaque, `LiveRelayQuote` follows it, and
   that work goes before C1.
