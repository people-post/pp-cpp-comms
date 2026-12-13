# Membership convergence — decisions

Prefix **MC**. MC001–MC006 accepted 2026-12-12 (Hongwei), from Hongwei's direction of the same day: the group chat resolves its
own differences with the owner's copy as the golden one; a call checks its starting state before it relies on it;
what follows when someone says a peer dropped is to be settled. Context: [DESIGN](DESIGN.md) (the field case, F1–F10).

Their Status lines say so: [V062](../p2p-av-calls/DECISIONS.md) (amended by MC002: a guest check never drops),
[V067](../p2p-av-calls/DECISIONS.md) (amended by MC003 and MC004: only the key's coordinator makes "gone" everyone's).
The group's list itself: [G012](../group-chat/DECISIONS.md#g012--owner-signed-roster-statement-any-online-member-can-relay-it), [G018](../group-chat/DECISIONS.md#g018--members-and-admins-sign-roster-changes-on-top-of-the-owners-statement).

---

## MC001 — The group's list converges on the owner's

**Date:** 2026-12-12
**Status:** Accepted (Hongwei, 2026-12-12)

**Context:** F1–F5. The owner's signed statement is already the authority and any member can hand it on; group copies
already carry the sender's copy state, and a device behind its sender asks it. What fails is reaching that point: the
add and the fold are each sent once, a device behind does not notice it from a change, the one member who could tell
it is refused unread, and a call carries nothing.

**Decision:**

1. **The owner's statement is delivered.** After a fold, the owner's device keeps a per-member "has it" set. A
   member's copy state at the new epoch or later (on any group copy or catch-up) counts as having it. The statement is
   sent again to those without it on the catch-up's own schedule (when messaging comes up, and after 30 s, 2 min,
   10 min), until each has it or has left.
2. **A device that is behind notices it from a change.** A change whose base statement is newer than the one held
   starts a catch-up from its sender, as a newer copy state does (same request, same limiter).
3. **A member's copy from a sender not on our list is read, then judged.** Today it is refused unread. Instead, a group
   copy from a sender this device shares no group with is read when it can be (a pair session, or the key_init the
   copy carries), at most one per sender a minute and 30 a minute across all senders. If it names a group this device
   is in and its copy state is ahead, a catch-up starts **from a member this device lists and grants** (the owner
   first, then any listed member), never from the stranger: to this device's relay the stranger's reply would wait
   behind the same allowance as her copy, and the grant that would let it through comes only from the catch-up. The
   statement and changes are signed, so any member's answer proves itself. The copy itself waits (held, not shown)
   until the catch-up shows the sender a member, and is dropped with a log line if it does not. At most 20 copies are
   held per group, the oldest dropped with a log line. Unread, over a bound, or unnamed: refused as today, now with a
   log line (`group copy refused (sender in no group with us) from=`). Her copy may not arrive at all (the
   store-and-forward relay lets a stranger send only a few messages); then the next copy from a listed member, a
   change (2) or a call's invite (MC002) starts the same catch-up.
4. **Relay grants follow the repaired list.** A grant is issued by the recipient and carried by the sender in each
   send, which the store-and-forward relay checks on that send (nothing cached, nothing remembered). A catch-up that
   adds a member makes this device issue that member its grant at once (`RelayGrantPeers`) and deliver it to them;
   the first send carrying it is a contact's. Sends the member had refused in the gap (a stranger's allowance spent,
   or a payment the recipient asks of strangers) are not held by the relay: the sender keeps them, logs each refusal
   with its reason, and resends them once it holds the grant. That is the only relay the
   group list feeds: the mesh relays (circuit, media) and the direct path (address disclosure) admit by saved
   contacts, so a co-member who is not a contact stays a stranger there whatever the roster says (a call's hop admits
   its joiners by call). A stranger refusal is not a hop failure: mesh's reach record never sees it, and comms' own
   hop-pick failures keep it out (pinned in the test bed: refused, grant refreshed, through within one retry).
5. **One source for the owner's draft.** `OwnerDraft` takes members from the same view it folds (statement + changes
   held), not from the roster rows; if the rows disagree with that view, the view wins and the rows are rebuilt, with
   a log line.
6. **No silent drops in membership.** Every refusal of a group copy, change or statement has a log line with its
   reason.

**Rationale:** The authority is already right; the gaps are delivery and detection. Each fix is local to the path that
missed: the owner confirms what it signed, a change exposes a gap the way a copy does, and the member who is missing is
the one most likely to talk to the device that lacks her.
**Alternatives:** Owner-only answers (blocks on the owner's device); a periodic full sync of every group (traffic for
nothing in the common case); trust unsigned lists from members (forgeable).
**Cost:** Reading a stranger's copy (3) costs at most 30 decrypts a minute and 20 held copies per group; the "has it"
set is per group, per fold.

---

## MC002 — A group call starts from verified membership; a guest check never drops anyone

**Date:** 2026-12-12
**Status:** Accepted (Hongwei, 2026-12-12). Amends V062 2 ("each participant's device checks the bringer against the group's roster and
refuses an invite that breaks the rule").

**Context:** F6. The caller sends the full list; each receiver filters it through its own group copy, and a stale copy
drops a member for the whole call, on that device only.

**Decision:**

1. **The invite carries the caller's group version and its proof, to members only.** A group call's invite (and a
   mid-call invite) carries the caller's copy state and a membership proof: the signed statement and unfolded changes
   it holds, produced by conversation (`ExportMembershipProof(group)`) and opaque to calls ([G012](../group-chat/DECISIONS.md#g012--owner-signed-roster-statement-any-online-member-can-relay-it),
   [G018](../group-chat/DECISIONS.md#g018--members-and-admins-sign-roster-changes-on-top-of-the-owners-statement)). Only entries that are
   members on the caller's list get the proof; a guest's invite carries none (a guest holds no group copy to repair,
   and the proof is the member list with its keys) and the guest labels everyone as the caller's list says. Each entry
   keeps its `guest` / `brought_by` as today.
2. **The proof is bounded.** At most 32 KiB, within the control lane's own cap (checked in M4); above it the invite
   carries the copy state only and a receiver that differs catches up from the caller (MC001's request).
3. **The receiver checks first.** Same copy state: nothing more (the common case). Otherwise calls hands the proof to
   conversation (`ApplyMembershipProof`), which applies it through the same path as a catch-up reply (the signatures
   prove it; the caller's word adds nothing), so the call repairs this device's group list. If this device holds the
   newer list, it sends its copy state back to the caller, which catches up from it. Calls only asks conversation
   "is X a member; if not, who brought them, and may they bring guests": it never reads statements or changes
   (`check_module_edges` holds it).
4. **Only what depends on membership waits for that check:** the guest labels, who may remove whom, who may bring
   whom. The ring, the connect, the key and the media do not.
5. **Two cases, never a silent drop:**
   - **Cannot verify yet** (a stale copy, no proof, a proof that does not cover them): the entry stays in the call,
     labelled "Unverified" (or "Guest" with its bringer, as the caller's list says) on every device the same way.
     `DropRefusedGuests` goes; its log line stays, as a label.
   - **Verified and against the rule** (this device's verified list shows a non-member whose bringer may not bring
     guests, V062 2): a policy refusal. The key's coordinator enforces it the way it ends anyone's part: it rotates the
     key without them and its roster moves them to Left (MC003), so they are cut off and their ask to rejoin is refused
     (only members ask, V053). Every device that can verify it logs it (`call guest refused (bringer may not bring
     guests) who=… brought_by=…`) and the screen says so; a coordinator that cannot verify yet labels them Unverified
     until its list can. No new wire.
6. **The same for every later call roster:** entries are labelled, never dropped, on membership.
7. **The screen's fields** (typed, on the call's participant row and the screen's member): `membership` = Member |
   Guest{bringer} | Unverified | Refused{bringer}; `can_remove` as today (V062 3: the owner and admins, so an
   Unverified tile offers Remove). The words and the tiles are the product's.

**Rationale:** The caller is a member whose messages already reach every invitee, so the invite is the one path open
to every device at the moment it matters; the group's own signed data makes it self-proving. A visible label keeps
V062's accountability ("who brought whom") without a silent split that nobody can see or repair.
**Alternatives:** Calls never touch the group list, only ask for a catch-up and wait (slower on the first call after a
missed add, and the call is split meanwhile); block the call until every receiver has synced (a sync failure fails the
call); trust the caller's marks without proof (a member could make a stranger look like a member); label and never
refuse (a member who may not bring guests could then bring anyone: a stale-copy fix turned into a policy bypass);
proof for every invitee (a guest would receive the member list).

---

## MC003 — A call participant's state has one writer per fact and only moves forward

**Date:** 2026-12-12
**Status:** Accepted (Hongwei, 2026-12-12). Amends V067 7 (a roster that no longer lists someone as joined) and V053 (rejoin stamps).

**Context:** F7, F8, F10. Every device sends its whole call roster after any change, and its view of others overwrites
theirs; a decline about anyone is taken from anyone.

**Decision:**

1. **Who may say what about whom:**

   | A row's move | Taken from |
   |--------------|-----------|
   | to Joined | the person's own accept or join; a roster entry with a join stamp newer than the one held (V053, as today) |
   | Joined → Left | the person's own leave; a signed removal (V062 3); the key's coordinator's roster sent with a rotation (V067 7) |
   | to Declined | the person's own decline (the sender is the account it names), and never over Joined |
   | to Missed | this device only (its own ring) |
   | sender state (mute, camera, hold) | the person's own messages, and rosters, for that person's row only when newer |

   Anything else in a received roster about someone else's presence is ignored (logged once per call and sender).
2. **Forward only.** Each join carries its stamp (`joined_at`); a Left names the join it ends, and applies only to that
   join or an older one. A stale message never undoes a newer state.
3. **Rosters keep flowing** (a newcomer still learns the list from them); they just cannot demote.
4. **The coordinator's roster is recognised by what it carries,** not by a new field: its sender is the key's
   coordinator as this device computes it (the lowest identity among the Joined), and its `media_epoch` is newer than
   the one this device holds. Released devices send that roster with the rotation already, so an older coordinator's
   Left is taken; the mixed-version run names that case from M2 on.

**Rationale:** One writer per fact removes the class of bug, not one path of it. The coordinator's rotation is the
only "gone" that also cuts the person off, so it is the only one that can be everyone's without leaving them half in.
**Alternatives:** Keep many writers and add stamps only (a newer wrong observation still wins); a call host (calls are
hostless, V062 alternatives).

---

## MC004 — "I can't hear X" is this device's; the call repairs the path instead of removing X

**Date:** 2026-12-12
**Status:** Accepted (Hongwei, 2026-12-12). Amends V067 3–4 (each device decides alone that someone is gone).

**Context:** F10, and the relay's part: members reach the hop and each other through different relays and links, so
one device can lose a person the others still hear.

**Decision:**

0. **Scope: a group call on the hop.** A 1:1 call, and a group call on its 1:1 path, have no coordinator role here and
   keep V067 as is (the call-wide watch).
1. **The tile says what this device knows.** Nothing from X for 3 s: "Reconnecting…" (as today). Nothing for the gone
   window (30 s) on a device that is not the key's coordinator: X stays in the call there, the tile reads "Can't hear
   {name}", and the device asks the hop where the fault is. The hop states which streams it forwards (its publishers
   list: a stream joins at its first forwarded frame and leaves with its publisher). **X's stream joined at the hop**
   while nothing comes: the fault is on this device's side, so it re-attaches (a takeover of its own seat, as a call's
   take supersedes, never a second seat: two count twice against the session's quoted seats and bandwidth), also
   when its own health reads suspect (not attached, no data lane, lane drops). **Never joined, or left:** X is not
   reaching the hop; nothing on this side can repair it, the tile stays "Can't hear", and the coordinator's own view
   decides (2). Re-attaches back off with full jitter on the first and every step (a hop hiccup loses X on every device
   at once; unjittered, they would come as one burst). Re-subscribing alone repairs nothing (the hop's subscriptions
   change only by subscribe and unsubscribe while attached) and is not used.
2. **The key's coordinator decides "gone" for everyone,** as now: it rotates without X, X is cut off and asks back in
   (V067 8). Its roster then moves X to Left everywhere (MC003).
3. **What this device hears and plays stays its own;** nothing it judges alone is sent to others as state.
4. **The screen's field** (typed, on live's participant view, replacing `quiet`): `hearing` = Heard | Reconnecting
   (the quiet window) | CantHear (past the gone window, kept). Live reports the level; calls decides that a
   non-coordinator keeps the person. The words are the product's.

**Rationale:** Being heard by some and not others is a path problem; removing the person for everyone fixes nothing
and hides it. The coordinator's view is the one tied to the key, so it is the one that can act.
**Alternatives:** Majority vote on "gone" (traffic and a quorum for a rare case); keep V067 4 (the field case's F10).
**Open:** the coordinator itself on a bad path (it would cut off someone the rest hear): its rotation gives X the
rejoin path (V067 8), which a working X takes at once; measured in the test bed.

---

## MC005 — The call's audio and its screen follow the same set

**Date:** 2026-12-12
**Status:** Accepted (Hongwei, 2026-12-12). Amends V067 7 (a departed publisher's stream goes, however they left).

**Context:** F9. Tiles are the Joined rows; playback is the stream set; only `ParticipantGone` and watched departures
remove a stream.

**Decision:**

1. **Calls gives live the set; live's step reconciles against it.** Calls pushes the wanted set (its Joined others)
   down as the session's participants; live never learns "Joined". Live's session step (1 s) reconciles the wanted
   streams against the session's set: the session's participants, plus the in-band joiners heard and not yet decided (an announced stream whose join ask has not come, counted as
   unasked; a joiner held for the product's admit or refuse). A stream of nobody in that set is dropped (`stream
   dropped participant=… why=not in the session`); a refused joiner's stream goes; a missing one of the set is
   subscribed. It runs on every step, also when every liveness window is 0 (a data-only session): it is about the set,
   not about liveness.
2. Removing a participant from live's table drops their stream whether or not liveness watched them yet.

**Rationale:** One set decides both what is shown and what is heard, so they cannot disagree, whatever path changed a
row. Joiners still being decided stay in it, so joining by link keeps its repair from the first frame (the in-band
join race).
**Pinned by:** a test-bed case for calls (a row demoted without a departure loses its stream), and a live simulator
case like the join-race tests: an admit that takes 3 s still admits the joiner and receives its data from the first
frame, with every liveness window 0.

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

**Rationale:** Every case here is about who received which message; only a bed that can withhold messages tests it,
and invariants catch the cases nobody thought of.
