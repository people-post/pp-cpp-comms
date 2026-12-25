# Membership convergence — decisions

Prefix **MC**. MC007 accepted 2026-12-21 (Hongwei). MC001–MC006 accepted 2026-12-12 (Hongwei), MC001, MC002 and MC004 narrowed 2026-12-13 (Hongwei: code
quality over features that do not fit), from Hongwei's direction of the same day: the group chat resolves its
own differences with the owner's copy as the golden one; a call checks its starting state before it relies on it;
what follows when someone says a peer dropped is to be settled. Context: [DESIGN](DESIGN.md) (the field case, F1–F10).

Their Status lines say so: [V062](../p2p-av-calls/DECISIONS.md) (amended by MC002: a guest check never drops),
[V067](../p2p-av-calls/DECISIONS.md) (amended by MC003 and MC004: only the key's coordinator makes "gone" everyone's).
The group's list itself: [G012](../group-chat/DECISIONS.md#g012--owner-signed-roster-statement-any-online-member-can-relay-it), [G018](../group-chat/DECISIONS.md#g018--members-and-admins-sign-roster-changes-on-top-of-the-owners-statement).

---

## MC001 — The group's list converges on the owner's

**Date:** 2026-12-12
**Status:** Accepted (Hongwei, 2026-12-12); amended 2026-12-13 (Hongwei): 1, 3 and 4 dropped, the existing catch-up
does their work.

**Context:** F1–F5. The owner's signed statement is already the authority and any member can hand it on; group copies
already carry the sender's copy state, and a device behind its sender asks it. What fails is reaching that point: the
add and the fold are each sent once, a device behind does not notice it from a change, the one member who could tell
it is refused unread, and a call carries nothing.

**Decision:** (numbers kept, so references hold)

1. *Dropped 2026-12-13:* the owner's per-member "has it" set and its resends.
2. **A device that is behind notices it from a change.** A change whose base statement is newer than the one held
   starts a catch-up from its sender, as a newer copy state does (same request, same limiter).
3. *Dropped 2026-12-13:* reading, holding and judging a copy from a sender not on our list. Such a copy stays refused
   unread, now with a log line (6).
4. *Dropped 2026-12-13:* issuing a repaired member's store-and-forward grant at once and resending sends refused in the
   gap. Grants keep following the list (`RelayGrantPeers`), so they are right once the list is.
5. **One source for the owner's draft.** `OwnerDraft` takes members from the same view it folds (statement + changes
   held), not from the roster rows; if the rows disagree with that view, the view wins and the rows are rebuilt, with
   a log line.
6. **No silent drops in membership.** Every refusal of a group copy, change or statement has a log line with its
   reason (a stranger's copy: `group copy refused (sender in no group with us) from=`).

As built (M3): the one catch-up limiter sits at the request (`StartCatchUp`, fresh asks only), so a copy, a change
and a call share it; the draft's rows give only the owner's own edit (the member it adds, removes or sets).

A device that is behind therefore catches up at the first of: a group copy from a listed member (its copy state), a
change (2), or a call's invite (MC002 1–3). The mesh relays and the direct path admit by saved contacts, not by the
list, so nothing else in the mesh depends on it.

**Rationale:** The authority is already right, and so is the repair (the catch-up). What was missing is noticing a gap
from a change, one source for the owner's draft, and a log line at every refusal. The dropped items each added state on
the ingest or delivery path (an acknowledgement set, a held queue with bounds, a resend queue) for windows the
catch-up closes at the next message or call.
**Alternatives:** The 2026-12-12 text (1, 3, 4 above): brought back only if the test bed shows a case the catch-up
leaves open. Owner-only answers (blocks on the owner's device); a periodic full sync of every group (traffic for
nothing in the common case); trust unsigned lists from members (forgeable).

---

## MC002 — A group call checks the caller's group version; a guest check never drops anyone

**Date:** 2026-12-12
**Status:** Accepted (Hongwei, 2026-12-12); amended 2026-12-13 (Hongwei): the copy state alone, no proof; the guest rule
stays with the bringer and the owner and admins. Amends V062 2 ("each participant's device checks the bringer against
the group's roster and refuses an invite that breaks the rule").

**Context:** F6. The caller sends the full list; each receiver filters it through its own group copy, and a stale copy
drops a member for the whole call, on that device only.

**Decision:**

1. **The invite carries the caller's group version, to members only.** A group call's invite (and a mid-call invite)
   carries the caller's copy state, an optional field (released builds ignore it). Guest entries get none (a guest
   holds no group copy). Each entry keeps its `guest` / `brought_by` as today.
2. *Dropped 2026-12-13:* a membership proof in the invite and its size bound.
3. **The receiver compares first.** Same copy state: nothing more (the common case). Behind: a catch-up from the caller
   (MC001's request, same limiter); its reply goes through the catch-up's path, so the call repairs this device's group
   list. Ahead: this device sends its copy state back to the caller, which catches up from it. Calls only asks
   conversation "is X a member; if not, who brought them": it never reads statements or changes (`check_module_edges`
   holds it). As built (M3): both orders ask the caller; the roster request carries the asker's copy state,
   and an answerer that sees the asker hold what it lacks asks back. An invite from a caller this device's copy does
   not list rings when the invite's copy state is newer, and starts the catch-up.
4. **Only what depends on membership waits for that check:** the guest labels and who may remove whom. The ring, the
   connect, the key and the media do not.
5. **Never a drop on membership.** An entry this device cannot verify yet (a stale copy) stays in the call, labelled
   "Unverified" (or "Guest" with its bringer, as the caller's list says) until its list catches up. `DropRefusedGuests`
   goes; its log line stays. V062 2 is kept where a guest is brought: a member's own device does not bring someone the
   group's preset does not let it bring (as today), and the owner and admins remove a guest (V062 3). No device
   refuses on its own copy, and nothing is cut off automatically.
6. **The same for every later call roster:** entries are labelled, never dropped, on membership.
7. **The screen's fields** (typed, on the screen's member): `membership` = Member | Guest{bringer} | Unverified,
   from the participant row's `brought_by` and this device's copy (`CallMembershipOf`: nothing new is stored, so a
   copy that catches up relabels at once); `can_remove` as today (V062 3: the owner and admins, so an Unverified tile
   offers Remove). The words and the tiles are the product's.

**Rationale:** The caller is a member whose messages already reach every invitee, so the invite is the one path open
to every device at the moment it matters, and the catch-up it starts is the group's own, signed repair: calls carries
a version, not the list. A visible label keeps V062's accountability ("who brought whom") without a silent split.
**Trade-off:** a member whose app was changed to ignore the preset could bring a guest; every device shows "Guest,
brought by {member}", and the owner and admins remove them, the same accountability V062 relies on for any guest.
**Alternatives:** The 2026-12-12 text: a signed proof in the invite (`ExportMembershipProof` / `ApplyMembershipProof`,
at most 32 KiB) and the key's coordinator refusing a verified breach (rotation, Left, a Refused label). Dropped: a
second apply path for signed data, a size bound and a fourth state, for what the catch-up and the label already
cover. Block the call until every receiver has synced (a sync failure fails the call); trust the caller's marks as
verified (a member could make a stranger look like a member).

---

## MC003 — A call participant's state has one writer per fact and only moves forward

**Date:** 2026-12-12
**Status:** Accepted (Hongwei, 2026-12-12); amended 2026-12-13 (Hongwei): a person's own frames are their join (5);
amended 2026-12-24 (Hongwei): the coordinator's Left leaves alone a device's own ring still waiting (1).
Amends V067 7 (a roster that no longer lists someone as joined) and V053 (rejoin stamps).

**Context:** F7, F8, F10. Every device sends its whole call roster after any change, and its view of others overwrites
theirs; a decline about anyone is taken from anyone.

**Decision:**

1. **Who may say what about whom:**

   | A row's move | Taken from |
   |--------------|-----------|
   | to Joined | the person's own accept or join; their own frames under the call's current key (5); a roster entry with a join stamp newer than the one held (V053, as today) |
   | to Left | the person's own leave; a signed removal (V062 3); the key's coordinator's roster sent with a rotation (V067 7) — whatever this device holds of them except its own ring still waiting: that ring is newer than the join the Left ends (2). Once it is answered or has run out, the coordinator's next roster counts again. A Left from anyone else taken while they still ring here would refuse their own accept that follows. Both found by the test bed (the exception on 2026-12-24) |
   | to Declined | the person's own decline (the sender is the account it names), never over Joined; a roster's word only of a row that is not Joined (how the others learn an invitee's answer), and not of one this device's own ring still waits for: that ring is newer than the answer the roster tells (extended 2026-12-25) |
   | to Missed | this device's own ring; a roster's word as for Declined |
   | sender state (mute, camera, hold) | the person's own messages, and rosters, for that person's row only when newer |

   Anything else in a received roster about someone else's presence is ignored (logged once per call and sender).
2. **Forward only.** Each join carries its stamp (`joined_at`); a Left names the join it ends, and applies only to that
   join or an older one. A stale message never undoes a newer state.
3. **Rosters keep flowing** (a newcomer still learns the list from them); they just cannot demote.
4. **The coordinator's roster is recognised by what it carries,** not by a new field: its sender is the key's
   coordinator as this device computes it (the lowest identity among the Joined), and its `media_epoch` is newer than
   the one this device holds. Released devices send that roster with the rotation already, so an older coordinator's
   Left is taken; the mixed-version run names that case from M2 on.
5. **A person's own frames are their join** (2026-12-13). Frames that open under the call's key come from someone who
   holds the key, so they accepted. Live tells calls of an announced stream heard with no participant on it
   (`live_event::Heard`, once while it stays so); calls finds whose stream it is among its rows, and a row that is
   neither Joined nor Left becomes Joined, and its roster goes out as after an accept. A Left stands until they join
   again by their accept or a roster; the coordinator's rotation without X ends it, since X's frames stop opening. X is
   the only writer of this fact, as of an accept. No new wire, no timer. Found by the test bed: 7 of 20 seeded runs
   left a device playing X with no tile for X.
6. **A roster that lacks someone gets ours back** (2026-12-13). A roster whose sender does not list as Joined someone
   this device has Joined gets this device's roster back, to that sender alone, once per such gap. Two devices that
   each missed the other's accept and every roster naming the other never announce to each other, so neither hears
   the other's frames (5 cannot start); the one who has both answers them. It costs nothing while everyone agrees.
   Found by the test bed (a seeded run where two members could not hear each other at all). Only a device that is in the
   call answers (2026-12-25): of one who is not, the other takes its own row alone, and that may be older than its asking
   to join.

**Rationale:** One writer per fact removes the class of bug, not one path of it. The coordinator's rotation is the
only "gone" that also cuts the person off, so it is the only one that can be everyone's without leaving them half in.
**Alternatives:** Keep many writers and add stamps only (a newer wrong observation still wins); a call host (calls are
hostless, V062 alternatives).

---

## MC004 — "I can't hear X" is this device's; only the key's coordinator removes X

**Date:** 2026-12-12
**Status:** Accepted (Hongwei, 2026-12-12); amended 2026-12-13 (Hongwei): no path repair of its own. Amends V067 3–4
(each device decides alone that someone is gone).

**Context:** F10, and the relay's part: members reach the hop and each other through different relays and links, so
one device can lose a person the others still hear.

**Decision:**

0. **Scope: a group call on the hop.** A 1:1 call, and a group call on its 1:1 path, have no coordinator role here and
   keep V067 as is (the call-wide watch).
1. **The tile says what this device knows.** Nothing from X for 3 s: "Reconnecting…" (as today). Nothing for the gone
   window (30 s) on a device that is not the key's coordinator: X stays in the call there and the tile reads "Can't
   hear {name}". This device's own path recovers as it does today (live's attach and lane recovery); MC004 adds no
   repair of its own. *Dropped 2026-12-13:* asking the hop's publishers list whose side the fault is on and
   re-attaching (a seat takeover) on it, brought back only if the test bed or the lab shows a device left on "Can't
   hear" while the others hear X.
2. **The key's coordinator decides "gone" for everyone,** as now: it rotates without X, X is cut off and asks back in
   (V067 8). Its roster then moves X to Left everywhere (MC003).
3. **What this device hears and plays stays its own;** nothing it judges alone is sent to others as state.
4. **The screen's field** (typed, on live's participant view, replacing `quiet`): `hearing` = Heard | Reconnecting
   (the quiet window) | CantHear (past the gone window, kept). Live reports the level; calls decides that a
   non-coordinator keeps the person. The words are the product's.

5. **As built (M4):** "the key's coordinator" is the coordinator of those who would remain (the lowest identity among
   the joined without X: the one who rotates without X), so a lost coordinator is decided by the next in line. A gone
   clock in live is heard again at X's next frame (it was kept until a leave), and a later silence is a gone of its
   own. The hop's owner hand-over (LS009 change 5) also runs when the coordinator's roster takes the owner out, not
   only on a device's own "gone". The call screen's member carries `hearing` too.

**Rationale:** Being heard by some and not others is a path problem; removing the person for everyone fixes nothing
and hides it. The coordinator's view is the one tied to the key, so it is the one that can act.
**Alternatives:** Majority vote on "gone" (traffic and a quorum for a rare case); keep V067 4 (the field case's F10);
the 2026-12-13-dropped path repair (1).
**Open:** the coordinator itself on a bad path (it would cut off someone the rest hear): its rotation gives X the
rejoin path (V067 8), which a working X takes at once; measured in the test bed.

---

## MC005 — The call's audio and its screen follow the same set

**Date:** 2026-12-12
**Status:** Accepted (Hongwei, 2026-12-12); 1 narrowed 2026-12-13 (Hongwei: no per-step reconcile, see 1). Amends V067
7 (a departed publisher's stream goes, however they left).

**Context:** F9. Tiles are the Joined rows; playback is the stream set; only `ParticipantGone` and watched departures
remove a stream.

**Decision:**

1. **What is heard follows the session's set, at each change of it.** Calls gives live the set (its Joined others, as
   the session's participants, through one call, `SetParticipants`); live never learns "Joined". A participant taken
   out of the set loses their stream: at once when liveness has not watched them yet (no leave will be reported),
   else with the leave the next step reports. An announced stream heard with no participant on it is told to calls
   (MC003 5): a row neither joined nor left becomes Joined, so the set grows; a Left stands, and its stream goes.
   *Narrowed 2026-12-13 (Hongwei):* the 2026-12-12 text had live's step reconcile every wanted stream against the set
   each second, with a carve-out for in-band joiners still being decided and a run with liveness windows 0. Every
   change of the set already passes through the two cases above, so the step would find nothing; and since nothing
   is dropped on a step, joiners still being decided need no carve-out.
2. Removing a participant from live's table drops their stream whether or not liveness watched them yet.

**Rationale:** One set decides both what is shown and what is heard, so they cannot disagree, whatever path changed a
row. Joiners still being decided stay in it, so joining by link keeps its repair from the first frame (the in-band
join race).
**Pinned by:** live's session test (a participant removed before liveness watched them loses their stream), the
group path's test (a heard stream whose row is Left goes), and the test bed's F9 case. The join-race tests stay as they
are: nothing on a step drops a joiner's stream.

---

## MC006 — Tested by a group-call test bed with a message switchboard

**Date:** 2026-12-12
**Status:** Accepted (Hongwei, 2026-12-12)

**Decision:**

1. **The test bed** ([DESIGN § The test bed](DESIGN.md#the-test-bed)): N devices with their group and call stacks in one
   process; a switchboard drops, delays or reorders messages by kind, sender and receiver; five invariants checked
   after settling.
2. **The field case first,** red before the fixes with its four symptoms; each phase turns its part green.
3. **Seeded random drops** over the same invariants, the seed in the failure; in the default ctest run a fixed small
   set, a larger set labelled like the audio matrix's full run.
4. **Unit tests per rule** (MC001–MC005), and a lab scenario in which one node misses an add, plus the mixed-version
   run against the newest older tag.
5. **As built (M3):** invariant 1 (group lists) is checked in the bed with each device's own group stack; invariant 5
   (refusal lines) by unit tests at each refusal site, since the bed does not run the receive path.

**Rationale:** Every case here is about who received which message; only a bed that can withhold messages tests it,
and invariants catch the cases nobody thought of.

---

## MC007 — A guest's removal travels with the call's key

**Date:** 2026-12-21
**Status:** Accepted (Hongwei, 2026-12-21: the unsigned set, accepting that a group member with a modified app could
put a guest out of a call). Adds to V062 3 (a guest's removal) and MC003 1 (to Left: a removal).

**Context:** A removal (`call_remove`, the owner or an admin, V062 3) reaches each device only by its own message,
resent at 2, 6 and 15 s. The coordinator's rotation without the guest carries a roster that says `left`. So a device
that missed every `call_remove` holds the guest as Left, not `Removed`, and MC003's rejoin rule still applies to them
there: a roster entry with a newer join stamp moves them back to Joined, and the key gate then passes them the next
key. A re-invite of a removed guest has the opposite gap: it lifts `Removed` only on the inviter's device.

**Requirement:** nobody holds a call's key without the removals that key was rotated for.

**Decision:**

1. **A counter per identity.** The call's removed set holds, per identity, a number `n`: odd is removed, even is
   readmitted, 0 is never removed. A removal moves an even `n` to `n + 1`; a lift moves an odd `n` to `n + 1`.
2. **It rides with the key.** The set (`removals: [{identity, n}]`) goes inside `call_media_key` on every send and
   resend, and on `call_invite` and `call_roster`. A device cannot adopt a key without the removals it was minted for.
   A key may be minted before its coordinator has a removal (the guest's own leave can rotate it first, or the
   coordinator missed the removal), and its resends stop for whoever already seals with it; so a set that grows goes
   with the device's roster to the key's coordinator, and from the coordinator to everyone in the call (found by the
   test bed: one run in four had the device that missed the removal as the coordinator).
3. **Merge is the max; absence never lifts.** A receiver keeps the larger `n` per identity. Older apps and devices
   that missed a removal leave the identity out of what they send, which changes nothing.
4. **`call_remove` carries its number** (`n`, additive): the remover sends the next odd number above what it holds,
   and every device applies that number, so a copy applied again changes nothing. A `call_remove` without one (an
   older app) changes nothing for an identity already removed here (odd), and otherwise moves it to the next odd
   number: resends, old or new, never count twice.
5. **A re-invite lifts explicitly.** An invite afresh of a removed guest, from someone allowed to bring guests, moves
   their `n` to the next even number, and the lift travels in the set like a removal; for an identity not removed here
   (even, or 0) it changes nothing. A later removal moves it on to the next odd number, so an old lift cannot undo it.
6. **One sender check.** A `call_remove` and a set are checked by the same rule (V062 3). With the group's list here,
   a `call_remove` from the owner or an admin, and a set from any member in the call. With no list here (a guest's own
   device, which can be the key's coordinator), both only about someone labelled a guest, as `call_remove` is today.
   From anyone else, ignored and logged.
7. **Only a labelled guest.** A removal applies only to a row labelled a guest (MC002 7). For anyone else it is held,
   not applied, and checked again at every later key, invite and roster (the group's own catch-up, MC002 1–3, brings
   the list up to date); nobody is dropped (MC002 5). A held removal applies once the row is labelled a guest.
8. **Applying a removal** is the removal as today: the row becomes `Removed`, the key gate refuses it, and the key's
   coordinator rotates when that row held the key. A `Removed` row cannot rejoin by a roster's stamp, so the leak above
   is closed on every device that holds the removal. A lift that takes an identity out lifts its `Removed` row.
9. **Bound.** At most 32 identities per call. When full, an entry gives way unless its identity has a row labelled
   a guest here, so held entries (members, or nobody here) cannot block a guest's removal; only 32 real guests removed
   in one call fill it, and beyond that new ones are ignored and logged. A count is taken only up to 2^20 + 1, odd, so nothing wraps around
   and at the bound the identity stays removed: an invite afresh whose lift cannot be taken is not sent, and neither
   is a removal the set cannot take (the row and the set never disagree).
10. **Restart.** Each row keeps its `removal_n` once it has had a removal or a lift (the store keeps the larger of
    the stored and the written), and the set is rebuilt from the rows when the call is next read (a restart, a
    rejoin). A `Removed` row stored with no number (a store without the field) rebuilds as 1.

**Limits, stated:**

- **The remover is not proven.** The set is unsigned: a member with a modified app can put a guest out (an invite
  afresh brings them back) or fill the set up to its bound. At the count's bound (rule 9) an invite afresh cannot
  bring the guest back in that call; a new call is not affected. A
  proven remover is MC007's alternative (a), for when a
  product needs it.
- **An older app as the key's coordinator** mints and sends keys without the set. New devices keep what they hold, as
  absence lifts nothing, but a new device that missed every removal and takes its key from an older coordinator is no
  better off than before MC007.
- **An older app's `call_remove`** carries no number: one case is left, a late copy of it arriving after a re-invite
  removes the guest again.
- **A store that does not keep `removal_n`:** a `Removed` row rebuilds as 1 after a restart. That is right for a first
  removal; after remove, re-invite and remove again across a restart, the restarted device carries 1 and may let the
  guest back in locally. The app's session store has to keep the field for a restart to be fully right.
- **The first key after a removal** can be minted without it (rule 2): a device that missed every `call_remove` holds
  that key without the removal until the set reaches it through the coordinator, one control-lane hop or two later.
  The removed guest gets no such key; the window is for the other devices' view.

**Rationale:** The removal is a call-scoped fact about guests, and the key is the one message everyone in the call
must take. Riding with it makes "holds the key" follow "was told of the removal" without a new message, an ack or a
signed format. The carriage already ties the set to the key, so numbering removals by epoch would buy nothing; a
counter per identity makes a removal and a lift unable to race from one state (each moves `n` past the other), and
the max makes the merge order-free. Rules 3, 6 and 7 make an unsigned set safe to merge: it never shrinks by absence,
it comes only from those a `call_remove` would, and it can reach no member.
**Alternatives:**

- (a) a signed removal record, relayed by any member and checked against the remover's standing: about twice the code
  and a new signed format; kept for when a product needs a proven remover.
- (b) the remover resends `call_remove` until each device acks: rests on the remover staying, and does not close the
  leak.
- (d) the key only after an accept: a round trip before first audio, a guest stranded when their bringer has left, and
  floor apps' calls fail on a keyless invite.
- Entries `{identity, epoch}` with separate lifts (the first draft): two lists and an epoch to pick on each device;
  the counter does the same with one number.
- A half-step (MC003's rejoin by roster stamp refused for a row the coordinator took out): not needed once the set
  rides with the key.

---

## MC008 — Whose word moves the call's key

**Date:** 2026-12-24
**Status:** Accepted (Hongwei, 2026-12-24). Adds to V002 (the key's coordinator), V003 (rotation) and MC007 (the
removals ride with the key); MC004's rule for silence is unchanged. Amends V067 8: when a device asks back in (8).

**Context:** Everyone in a call holds its key, and until now any of them could send the next one: a device took the
highest epoch it was sent. The key's coordinator (the lowest identity joined, V002) was only who *should* mint.

**Requirement:** a device takes the call's key from its coordinator, and once a member is out, the coordinator's key is
the one everyone ends up on.

**Decision:**

1. **A key and its roster are one.** A key is taken only with the same sender's roster at the same epoch, in whichever
   order they come (kept for 15 s). The two are refused when that roster has someone joined who was taken out here
   (`Removed`); this device then sends its own roster back, with the removals. For someone who only left here they are
   taken, and a key without them stays due (7).
2. **The lowest identity joined has the word,** its roster applied first (MC003 4). Its key is taken when it is newer,
   or at any epoch when the one who gave the held key is no longer joined or is a higher identity. Anyone else's is
   taken only when they gave the held key and theirs is newer: an inviter bringing a joiner's key up to date.
3. **The coordinator says it again:** after a rotation (at once, then at 2, 6 and 15 s), to whoever it learns has
   joined, and in a group call every 30 s for as long as the call lasts.
4. **A key is its bytes,** not its epoch's number. One held before is never taken again, so a late copy moves nothing:
   not after this device left and came back in either, and its key store tells of those from before a restart. Only an
   invite brings one again. A device that is not in the call, nor being let in, reads no key.
   A key's epoch is at most 1024 above the held one's, and an invite's at most 2^31.
5. **What one member said of another falls with that member.** A row that another's roster took out remembers who said
   so. When they are taken out themselves (a removal, or out of the group), the row is joined again. Nobody returns by
   their own word.
6. **A roster moves no epoch, and a leave is only ever about its sender.** Someone who shares no relay with the call is
   told (`call_hop_refuse`) and leaves on their own word. That refusal is taken from the call's owner only (V054;
   narrowed 2026-12-24 from anyone joined), answers no one report, and ends nothing a later join began.
7. **A key that is due and does not come is noticed.** A leave or a removal makes a key due, unless the one held was
   made without them already. After 45 s with none (new bytes, and a roster without them), the next in line takes those
   before it as gone and mints; it passes over anyone it has not heard for the gone window. A device that is not next
   leaves after 90 s and asks back in. The time a device slept does not count.
8. **Left out together is left out.** A device asks back in when, for the shut-out window, at least as many of the
   others send what it cannot open as send what it can (one opened frame in the quiet window counts a member as heard).
   It only asks, twice at most and then not for a minute: a frame that does not open is nobody's word about who sent it,
   so nobody is dimmed for it and no device leaves for it. A device that can open nothing leaves as before (V067 8).

`CallKeyAuthority` holds the rules (1, 2, 4, 5, 7) as values; the session workflow keeps one per call.

**Limits, stated:**

- **A device that does not know someone is out** can still be moved by them, whatever their identity: until a roster
  brings the removal (30 s, once it is reachable), or for someone out of the group, until the group's own list reaches it.
- **A member still in the call can disrupt it:** say others are gone, or tell one device alone that it leaves. The second
  can have a coordinator that is there taken as gone, once; it asks back in. So can a device that may not take the
  coordinator's key for a reason of its own (4).
- **A coordinator that never heard a leave** is taken as gone after 45 s, and asks back in.
- **Someone gone who is kept "heard"** puts the turn (7) off to 90 s, when those who are not next leave and ask back in.
- **A device that asks back in takes the first invite** from anyone joined, until the coordinator's next key (30 s). A
  member could bring that about again and again, about once a minute: they disrupt that device, and hear nothing new.
- **With three or more taken as gone at one turn** the call can stay in two.
- **Older apps** follow the highest epoch as before, and send what a newer device needs: a key and a roster, on a
  rotation and each resend.
- **An epoch near the bound** (4) after a member walked it up: that call takes no one new; a new call is not affected.

**Wire:** none. The roster goes before the key now; either order is read.
**Cost:** two small messages to each member of a group call every 30 s, from one device.
**Rationale:** Authority by each device's own rows needs no new message, no signature and no vote, and every device
reaches the same answer from the same rows. The pair makes a key say whom it was made for, so a stale coordinator cannot
bring anyone back. What a member sends stops counting when they are out, whatever they sent, so nothing they do before
that has to be told apart from an honest mistake.
**Alternatives:**

- Who a device hears, as part of the authority: a frame is sealed with the key all of them hold, so it proves no
  sender; and devices that hear different people would hold different keys (the call splits).
- A signed key message: a member is entitled to sign one; the question is whose counts.
- A device's own answer to "am I behind?" (asking for the current key, a group's version in the roster): left for a
  later step; it shortens how long a device that missed everything stays so.
