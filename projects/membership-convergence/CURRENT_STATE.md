# Membership convergence — current state

**Updated:** 2026-12-21
**Phase:** M6, a guest's removal travels with the key (MC007, accepted 2026-12-21): built; the mixed-version lab run
left. M1–M5 done (M1–M2 released in v0.27.0, M3 in v0.28.0, M4 in v0.31.0). MC001–MC006 accepted (Hongwei,
2026-12-12).

Ordering and checkboxes: [PHASES.md](PHASES.md). Why: [DECISIONS.md](DECISIONS.md).

## Now

1. **M0 — the design (accepted 2026-12-12).** From Hongwei's direction of 2026-12-12 and a field report
   ([DESIGN § The field case](DESIGN.md#the-field-case)): the code paths are read and listed (F1–F10); which fired that
   day is inferred (no field logs exist); the test bed reproduces it.

2. **Narrowed (Hongwei, 2026-12-13: code quality over features that do not fit).** MC002 carries the caller's copy
   state, not a proof; a device behind catches up through the group's own path, and the guest rule stays with the
   bringer's device and the owner and admins (no coordinator refusal, no Refused state). MC001 keeps 2, 5 and 6; the
   owner's resend set, held stranger copies and grant resends are dropped. MC004 keeps "Can't hear" and the
   coordinator's "gone", without a path repair of its own. Six phases become five (M4 was the proof).

3. **M1 — the test bed.** The bed holds N call stacks with a switchboard; F6–F9 are known reds with their
   expected symptoms. Its seeded drops found a case the design missed: a device that misses X's accept and every
   roster naming X plays X with no tile (7 of 20 seeds). MC005 as written would have made that "can't hear X";
   amended instead (Hongwei, 2026-12-13): X's own frames under the current key are X's join (MC003 5).

4. **M2 — the call's own state.** Built, one commit per rule: a decline is its own account's word and never over
   Joined; a roster takes a joined row out only on its own word or the key's coordinator's; a person's frames are
   their join (MC003 5); a roster that lacks someone gets this device's roster back (MC003 6, found by the bed: two
   members who never announced to each other); nobody is dropped on membership, labelled Member, Guest or Unverified
   instead (MC002 5–7); what is heard follows the session's set (MC005). The bed's known reds are all green.
   MC005 narrowed with it (Hongwei, 2026-12-13): no per-step reconcile, since every change of the set already drops
   or keeps the stream. The bed's stress runs found its roster cases flaky (one in three): its injecting device
   was sometimes the key's coordinator, whose word is taken by design; fixed in the bed, and a stranger's Left about
   someone still ringing is now refused as MC003 1's table says. Released in v0.27.0.

5. **M3 — the group's list converges.** Built, one commit per rule: a change over a newer statement asks its sender
   (MC001 2); the owner's draft lists what its view folds (MC001 5); every refusal says why (MC001 6); a group call's
   invite carries the caller's copy state, and either order asks the caller, which asks back when the asker holds
   more (MC002 1, 3); an invite from a caller this device's copy lacks rings when the caller's copy is newer. The bed
   runs each device's group stack: a device that missed an add rings and catches up, and so does a caller. The app
   passes the catch-up port to the call's conversation. Left: the gate (with the mixed-version run).

6. **M4 — "can't hear" is local.** Built, one commit per rule: only the coordinator of those who would remain takes a
   lost participant as gone (and rotates); any other device keeps them, logs it, and sends nothing; the bed's F10 pair
   (a device that cannot hear a member keeps her and the call agrees; the coordinator's word reaches everyone). Live's
   view and the call screen's member say `hearing` (Heard, Reconnecting, CantHear). Two gaps found and closed: a
   gone clock never came back when frames did, and a roster that took the owner out never handed the hop over.
   Released in v0.31.0.

7. **M5 — the lab and the docs.** Comms' lab C16 and C17: four devices, one of which missed an add (its copy of the
   list older, without the added one), then a group call from a member or from the one it missed; every device hears
   the three others on the relay, and the device behind keeps the one it missed, labelled Unverified (the lab has no
   catch-up, so it stays behind for the whole call). C16 runs with either of the two on the newest older tag. CALLS.md
   says the rules as built (membership in a group's call; "can't hear" in participant liveness).

8. **M6 — a guest's removal travels with the key.** v0.48.2 made a removal stick on every device that received it and
   gated every key on it, but a device that missed every `call_remove` still held the guest as Left, so a roster's
   newer join stamp could bring them back and the next key with them. MC007 (Hongwei, 2026-12-21): the removed set,
   unsigned, a counter per identity (odd removed, even readmitted), rides in every key, invite and roster;
   merged by max, explicit lifts, guests only, kept on the rows across a restart. The design is in
   [DESIGN § A guest's removal and the key](DESIGN.md#a-guests-removal-and-the-key-mc007). Built, one commit per
   step: the wire (`removals` on the key, the invite and the roster; `n` on `call_remove`); `CallRemovedSet` and one
   sender check shared with `call_remove` (`TakesRemovalFrom`); the workflow (made, carried, taken, applied, kept on
   the rows); the direct pair's doorway (the current epoch or the one before in the key ring's grace, and the key
   gate). The bed's case (every `call_remove` dropped to one device) was red without the set: that device held the
   guest Left, and a member's roster with a newer join stamp put her back in there with the key; green with it. Found
   on the way: when the guest's own leave rotates the key before the coordinator has the removal, that first key
   carries no set; its resends (2, 6, 15 s) do. Left: the mixed-version lab run.

9. **M7 — whose word moves the call's key.** MC008 (Hongwei, 2026-12-24): a key is taken with its sender's roster,
   from the lowest identity joined, and the next coordinator's replaces the last one's at any epoch. Built with the
   bed's eleven scenarios. Found on the way: the owner's refusal at the hop answered one report, so a joiner that had
   sent a newer one took it as stale and stayed; it is final now. And two devices left out together kept hearing each
   other, so neither noticed; they ask back in now. And a device that left and asked back in at once was refused by
   whoever rang it back, on the coordinator's word about its earlier stay (MC003 1's amendment). Known red, a step of
   its own: a call whose answers are all lost on their way to the caller never settles
   (`CallMembershipLostAnswersTest`, with the larger set).

## Related

| Item | State |
|------|-------|
| Logs from the field case | None: the product collects no logs (Hongwei, 2026-12-12). Which path fired stays inferred; the test bed reproduces it |
| The released builds | Backport agreed (Hongwei, 2026-12-12): the release line takes M2 (logic plus the tile labels and their copy: Member, Guest, Unverified) and MC001 2 and 6; M3–M4 reach users by pin move |
