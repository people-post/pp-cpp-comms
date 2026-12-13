# Membership convergence — phases

Ordering only; status lives in [CURRENT_STATE.md](CURRENT_STATE.md). Design: [DESIGN.md](DESIGN.md). One PR per
phase (commits per step, draft until done); each runs the test bed (from M1), the golden traces, the lab and the
mixed-version run against the newest older tag.

## M0 — This design accepted

- [ ] Hongwei reviews DESIGN and DECISIONS; MC001–MC006 accepted or amended; V062 and V067's Status lines change in
      the same PR.

## M1 — The test bed, and the field case red (MC006)

- [ ] N devices with group and call stacks in one process; the switchboard (drop, delay, reorder by kind, sender,
      receiver); the five invariants.
- [ ] The field case as a scenario: its four symptoms reproduced, listed as known reds (run and printed, not asserted,
      as the audio matrix did) until the phase that fixes each.
- [ ] Seeded random drops, a small fixed set by default, a larger set by label.

**Wire:** none. **Size:** M.

## M2 — The call's own state (MC003, MC005)

- [ ] One writer per fact; forward only; decline only from its own account, never over Joined.
- [ ] Streams reconciled against the session's set each step (participants plus in-band joiners not yet decided;
      also with liveness windows 0); an unwatched removal drops the stream; the slow-admit join case.

**Wire:** none (what is sent is unchanged; what is taken narrows). Fixes symptom 3 (tile gone, audio stays).
**Size:** S–M.

## M3 — The group's list converges (MC001)

- [ ] The owner's statement confirmed per member and resent; a change with a newer base starts a catch-up.
- [ ] A copy from a sender not on our list is read, held and judged by a catch-up; refusals logged.
- [ ] Grants refreshed on a repaired list; `OwnerDraft` from one source.

**Wire:** none new (catch-up request and reply as today). Fixes the root of symptoms 1–2 when any group copy flows.
**Size:** M.

## M4 — A call starts from verified membership (MC002)

- [ ] The invite carries the copy state and proof (optional fields); the receiver applies it before labelling.
- [ ] `DropRefusedGuests` goes: labels, never drops; "Unverified" for an entry nobody can prove.
- [ ] Mixed-version lab: an older device in the call keeps its own behaviour; nobody new is dropped.

**Wire:** optional invite fields. Fixes symptoms 1–2 when the call is the first message after a missed add.
**Size:** M.

## M5 — "Can't hear" is local; the path is repaired (MC004)

- [ ] Non-coordinators keep a gone participant as "can't hear" and repair their path; the coordinator alone moves them
      to Left (with its rotation).
- [ ] The screen field for "can't hear" (the product renders it: its copy and its tile are the product's).

**Wire:** none. **Size:** S–M.

## M6 — The lab scenario and docs as built

- [ ] A lab scenario: one node misses an add, then a group call; every node hears every other.
- [ ] CALLS.md and the module docs say the rules as built.
