# Calls through live — current state

**Updated:** 2026-12-23
**Phase:** C0: the design and CT001–CT007 accepted (2026-12-23), the review's points written in; the design PR to be
approved and merged, then C1. Nothing is built. Every release of this project is tagged only after the app's `main`
has built against its candidate.

Ordering: [PHASES.md](PHASES.md). Why: [DECISIONS.md](DECISIONS.md).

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
