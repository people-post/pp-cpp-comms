# Membership convergence — phases

Ordering only; status lives in [CURRENT_STATE.md](CURRENT_STATE.md). Design: [DESIGN.md](DESIGN.md). One PR per
phase (commits per step, draft until done); each runs the test bed (from M1), the golden traces, the lab and the
mixed-version run against the newest older tag.

## M0 — This design accepted

- [x] Hongwei reviews DESIGN and DECISIONS; MC001–MC006 accepted (2026-12-12); V062 and V067's Status lines say so
      (with the group chat's move here, the next docs PR).

## M1 — The test bed, and the field case red (MC006)

- [ ] N devices with group and call stacks in one process; the switchboard (drop, delay, reorder by kind, sender,
      receiver); the five invariants.
- [ ] The field case as a scenario: its four symptoms reproduced, listed as known reds (run and printed, not asserted,
      as the audio matrix did) until the phase that fixes each.
- [ ] Seeded random drops, a small fixed set by default, a larger set by label.

**Wire:** none. **Size:** M.

## M2 — The call's own state, and no silent drop (MC003, MC005, MC002 5–7)

- [ ] One writer per fact; forward only; decline only from its own account, never over Joined; the coordinator's
      roster recognised by its sender and `media_epoch` (an older coordinator's too, in the mixed-version run).
- [ ] `DropRefusedGuests` goes: an entry this device cannot verify is labelled, never dropped; a verified breach of
      V062 2 is refused by the key's coordinator (rotation, Left), logged and shown.
- [ ] Screen fields: `membership` (Member | Guest{bringer} | Unverified | Refused{bringer}) and `can_remove`, typed.
- [ ] Streams reconciled against the session's set each step (participants plus in-band joiners not yet decided;
      also with liveness windows 0); an unwatched removal drops the stream; the slow-admit join case.

**Wire:** none (what is sent is unchanged; what is taken narrows). Fixes symptom 3 (tile gone, audio stays) and the
silent split of symptoms 1–2 (she stays in every device's call, labelled until verified).
**Size:** S–M.

## M3 — The group's list converges (MC001)

- [ ] The owner's statement confirmed per member and resent; a change with a newer base starts a catch-up.
- [ ] A copy from a sender not on our list is read, held and judged by a catch-up from a listed, granted member (the
      owner first), never from the stranger; refusals logged.
- [ ] On a repaired list the new member's store-and-forward grant is issued and delivered at once; sends refused in the
      gap are kept, logged and resent with it; a stranger refusal kept out of comms' hop-pick failures:
      refused, grant refreshed, the next attempt goes through within one retry.
- [ ] `OwnerDraft` from one source; the global and per-group bounds on held stranger copies.

**Wire:** none new (catch-up request and reply as today). Fixes the root of symptoms 1–2 when any group copy flows.
**Size:** M.

## M4 — A call starts from verified membership (MC002)

- [ ] Conversation's `ExportMembershipProof` / `ApplyMembershipProof` (the catch-up reply's path); calls carries it
      opaque, to member entries only, at most 32 KiB (else the copy state alone and a catch-up).
- [ ] The receiver applies it before labelling: "Unverified" becomes Member, Guest or Refused.
- [ ] Mixed-version lab: an older device in the call keeps its own behaviour; nobody new is dropped.

**Wire:** optional invite fields. Verifies on the first call after a missed add (M2 already keeps her in, unverified).
**Size:** M.

## M5 — "Can't hear" is local; the path is repaired (MC004)

- [ ] Group calls on the hop: non-coordinators keep a gone participant as "can't hear" and repair their path (full
      jitter): the hop's publishers list says whose side the fault is on; ours → re-attach (a seat takeover, never a
      second seat), X's → nothing to repair here; the coordinator alone moves
      them to Left (with its rotation). 1:1 paths unchanged.
- [ ] The screen field `hearing` (Heard | Reconnecting | CantHear) on live's participant view, replacing `quiet`.

**Wire:** none. **Size:** S–M.

## M6 — The lab scenario and docs as built

- [ ] A lab scenario: one node misses an add, then a group call; every node hears every other.
- [ ] CALLS.md and the module docs say the rules as built.
