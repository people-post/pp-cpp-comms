# Membership convergence — phases

Ordering only; status lives in [CURRENT_STATE.md](CURRENT_STATE.md). Design: [DESIGN.md](DESIGN.md). One PR per
phase (commits per step, draft until done); each runs the test bed (from M1), the golden traces, the lab and the
mixed-version run against the newest older tag.

## M0 — This design accepted

- [x] Hongwei reviews DESIGN and DECISIONS; MC001–MC006 accepted (2026-12-12); V062 and V067's Status lines say so
      (with the group chat's move here, the next docs PR).

## M1 — The test bed, and the field case red (MC006)

- [x] N devices with call stacks in one process, each with its own copy of the group's list; the switchboard (drop,
      hold, release by kind, sender, receiver); invariants 2–4. Invariant 1 (the group's list) comes with the
      conversation stack in M3, invariant 5 (refusal lines) with the log lines in M2.
- [x] The field case's paths as known reds (F6–F9; F9 is symptom 3, tile gone and audio kept), each with its expected
      symptom, until the phase that fixes it. F10 gets its case in M4.
- [x] Seeded drops: seeds 1–3 by default, 4–23 under `membership-full`. 7 of 20 end with a device playing X with no
      tile for X (a missed accept or roster): MC003 5.

**Wire:** none. **Size:** M.

## M2 — The call's own state, and no silent drop (MC003, MC005, MC002 5–7)

- [x] A person's own frames under the current key are their join (MC003 5); the seeded known reds go green.
- [x] A roster that lacks someone this device has joined gets this device's roster back, once per gap (MC003 6).
- [x] One writer per fact; forward only; decline only from its own account, never over Joined; the coordinator's
      roster recognised by its sender and `media_epoch` (an older coordinator's too: the mixed-version run, at the
      gate).
- [x] `DropRefusedGuests` goes: an entry this device cannot verify is kept, never dropped; its log line stays.
- [x] Screen fields: `membership` (Member | Guest{bringer} | Unverified, `CallMembershipOf`) and `can_remove`, typed.
- [x] What is heard follows the session's set (MC005, narrowed 2026-12-13: at each change, no per-step reconcile): an unwatched
      removal drops the stream; a heard stream whose row is Left goes.
- [x] A Left is its own word or the coordinator's whatever this device holds (MC003 1); the bed's stranger is never
      the coordinator (its identities are new each run, so one run in three injected the coordinator's word).

**Wire:** none (what is sent is unchanged; what is taken narrows). Fixes symptom 3 (tile gone, audio stays) and the
silent split of symptoms 1–2 (she stays in every device's call, labelled until verified).
**Size:** S–M.

## M3 — The group's list converges, and a call checks the caller's version (MC001 2, 5, 6; MC002 1, 3)

- [x] A change with a newer base starts a catch-up from its sender.
- [x] `OwnerDraft` from one source: the view (statement plus held changes); the rows give only the owner's own edit,
      and rows that differ are logged and rebuilt.
- [x] Every refusal of a group copy, change or statement has its log line (a stranger's copy included).
- [x] A group call's invite carries the caller's copy state to member entries; a receiver behind catches up from the
      caller, one ahead is asked back by its invitee (the roster request carries the asker's copy state);
      "Unverified" becomes Member or Guest once the list catches up.
- [x] An invite from a caller this device's copy does not list rings anyway when the invite's copy state is newer
      (today it is ignored: "sender not in the group"), and starts the catch-up.
- [x] The bed's group lists (invariant 1) checked with each device's own group stack; refusal lines (invariant 5)
      checked by unit tests at each refusal site, since the bed does not run the receive path.
- [x] Mixed-version lab: an older device in the call keeps its own behaviour; nobody new is dropped (each phase's
      gate ran the lab against the newest older tag; M5's C16 runs with the device behind, or the one it missed, on it).

**Wire:** one optional invite field (released builds ignore it); catch-up request and reply as today. Fixes the root of
symptoms 1–2: a device behind catches up at the next group copy, change or call.
**Size:** M.

## M4 — "Can't hear" is local (MC004)

- [x] Group calls on the hop: a non-coordinator keeps a gone participant as "Can't hear"; the coordinator alone moves
      them to Left (with its rotation). 1:1 paths unchanged. The F10 scenario in the bed.
- [x] The screen field `hearing` (Heard | Reconnecting | CantHear) on live's participant view, replacing `quiet`
      (and on the call screen's member, replacing `reconnecting`; both kept, deprecated by their doc comments).
- [x] Found on the way: a participant taken as gone and kept is heard again when their frames come (live's clock kept
      Gone until a leave); a roster that takes someone out re-checks the group's owner (the hand-over ran only from a
      device's own "gone").

**Wire:** none. **Size:** S.

## M5 — The lab scenario and docs as built

- [x] A lab scenario: one node misses an add, then a group call; every node hears every other. As built: C16 (a
      member calls) and C17 (the one it missed calls: the device behind rings on the newer copy), four devices on the
      relay, the device behind labelling the one it missed Unverified; the lab node's `group` takes a copy `epoch`, and
      its `state` says each row's `membership` and each participant's `hearing`.
- [x] CALLS.md and the module docs say the rules as built (CALLS.md § Group calls, "Membership in a group's call", and
      § Participant liveness; live's README and the live-sessions design: `hearing`).

## M6 — A guest's removal travels with the key (MC007)

- [x] The removed set: a counter per identity, merge by max, the bound, one sender check with `call_remove`, the
      guest-only rule (held otherwise); `call_remove` carries `n`; `removal_n` kept on the rows, the set rebuilt at
      start.
- [x] Carried in every key send and resend, every invite and every roster; a re-invite lifts.
- [x] The rejoin-by-stamp leak shown red in the bed (every `call_remove` dropped to one device), then green; a late
      joiner learns the set from its invite; the remover gone; a lift against a stale entry; absence lifts nothing.
- [x] The direct pair's doorway: the current epoch or the grace, and the key gate.
- [x] CALLS.md (Removal, Key gate) says the fields (MESSAGE_CATEGORIES lists kinds, not fields: unchanged).
- [ ] The mixed-version lab run against the newest older tag.

**Wire:** one optional list on three messages and one optional number on `call_remove` (released builds ignore them).
**Size:** M.

## M7 — Whose word moves the call's key (MC008)

- [x] The key ring takes the product's word for which key is newest, at any epoch; a rotation's hold counts its key.
- [x] `CallKeyAuthority` and its tests: whose key, the pair, what is due, who marked whom gone.
- [x] The workflow: the pair taken or refused, the coordinator's steady sends and its key to whoever joins, the turn when
      a key is due, leaving and asking back in.
- [x] A leave about its sender alone; the hop's refusal final, and from someone joined only.
- [x] The bed: a key from a member who is not the coordinator, the next coordinator's after the last one's, two keys at one
      epoch, a roster that names another epoch, a coordinator whose frames come but whose key does not, a leave told to one
      device alone, two devices that take their turn at once, an old key and roster again after a leave and a rejoin and
      after giving up at the turn's end (asked back in before the key moved on, and after).
- [x] A device's own ring still waiting outlasts the coordinator's Left (MC003 1, amended).
- [x] Asking back in when as many of the others cannot be opened as can.
- [ ] Later: a device that asks for the current key, and the group's version in the roster.

**Wire:** none. **Size:** M.
