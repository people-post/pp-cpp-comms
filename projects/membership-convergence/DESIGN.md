# Membership convergence — design

## The field case

A group of 7; its owner H; an admin X added M, then L (M second to last, L last). Soon after, a group call on
release-candidate builds:

1. H hears everyone; M hears everyone.
2. Only H hears M; the other five do not.
3. M's tile was on H's screen at first, then went; H still heard her. Nobody else ever showed her.
4. L, added after M by the same admin, was in the call everywhere.
5. M is not a contact of some of the members.

## How the code produced it

Read in the code (the release candidate's group and call code is the same as this repository's in every line below,
apart from comments). Which of the paths fired that day is inference: no field logs exist; the test bed reproduces them.

### The group's member list (F1–F5)

The list is the owner's signed statement plus the signed changes on top of it (an admin's `add`, a member's `leave`,
…); every device rebuilds its roster from the statement and the changes it holds (`group_roster_sync::ApplyView`), and
the owner folds the changes into its next statement ([G012](../group-chat/DECISIONS.md#g012--owner-signed-roster-statement-any-online-member-can-relay-it), [G018](../group-chat/DECISIONS.md#g018--members-and-admins-sign-roster-changes-on-top-of-the-owners-statement); wire:
[WIRE § Owner-signed roster](../../modules/conversation/docs/WIRE.md#owner-signed-roster)).

- **F1 — An add is sent once.** The admin's device signs the `add`, applies it, and sends it to each member it lists
  as a best-effort direct message (`GroupMembershipWorkflow::FanOutChange`); the newcomer alone gets the full bundle.
  The owner's fold (`ScheduleFold`, 3 s) sends its new statement once, best effort (`SignAndSendRoster`). Nothing
  resends either, and nothing asks whether they arrived.
- **F2 — A device that is behind does not notice.** A received change whose base is a newer statement than the one
  this device holds (L's add, made on a list with M) applies, and starts no catch-up. The only triggers are a group
  copy whose copy state differs (`NoteCopyState`) and a restore.
- **F3 — The one who could repair it is refused.** M's own group copies to a device whose roster lacks her are
  rejected before they are read (`ThreadReceivePipeline`: no group shared with the sender → `HardReject`;
  [group chat § Inbound ingest](../group-chat/DESIGN.md#inbound-ingest)), with no log line, so her copy state never reaches it. The device's store-and-forward relay grants come from the same roster
  (`RelayGrantPeers`): to it, M is a stranger, whose few allowed messages may already be spent. The direct path and
  circuit admission follow saved contacts, not rosters: a co-member who is not a contact (point 5) is reached only
  through relays.
- **F4 — A call sends no group copies.** A group that calls right after its adds holds the gap through the call.
- **F5 — The owner can sign a list that folds an add but omits its member.** `OwnerDraft` takes the members from the
  owner's roster rows and the folded changes from the statement and the changes held; the rows are stale when
  `ApplyView` returned early (the metadata's epoch ahead of the held statement). Every device that takes that statement
  drops the add as folded and loses the member; a later add counts everywhere.

So with F1 + F2 + F4, a device that missed M's add took L's and lacked M for the whole call. F5 is a second way to the
same state.

### The call (F6–F10)

- **F6 — Each receiver filters the caller's list through its own group copy.** The invite carries the full list;
  `SeedInviteRoster` and every later `CallRoster` run `DropRefusedGuests`: an entry not in this device's group roster,
  and not brought by a member allowed to bring guests, is dropped (one log line). On the five devices M was dropped;
  from then on `SenderIsInCall` refused her control messages, her stream was never subscribed, her frames never
  played. She played theirs: her device took their rows from H's list.
- **F7 — Every device speaks for everyone.** After any change (a mute, a join) a device sends its whole call roster to
  everyone joined (`fan_out_joined(… CallRoster …)`); entries that say Left, Declined or Missed overwrite a Joined row
  with no stamp check (`ApplyCallRosterToStore`; only Joined / Ringing / Invited entries are guarded).
- **F8 — A decline about anyone, from anyone.** `HandleInboundDecline` writes Declined for the identity the detail
  names, over a Joined row, without checking it against the sender (an accept is checked), and drops no stream.
- **F9 — The screen and the audio follow different sets.** Tiles are the Joined rows. Playback is the stream set
  (the hop path's wanted streams), added while someone is Joined and removed only by `ParticipantGone`. A row that
  leaves Joined by F7 or F8 removes the stream only if liveness watched that person already
  (`LiveParticipants::Remove` erases an unwatched participant silently): on H, M's tile went and her audio stayed.
- **F10 — One device's observation becomes everyone's state.** Liveness is judged per device (V067 4); the device that
  judged someone gone writes Left and, through F7, tells everyone, though only the key's coordinator rotates the key
  (so the person is not cut off, never asks back in, and stays half in).

### Logs that tell (lab, tests, own devices)

| Path | On H | On another member |
|------|------|-------------------|
| F1/F2 | `member added by invite … member=M` on X | a `group change add` line for L, none for M; no `Roster catch-up` after |
| F5 | `changes folded group=` around M's add | M's add `status=dropped reason=folded` |
| F6 | — | `Roster entry dropped (guest not brought by a member allowed to) … who=M`, then `call control dropped (sender not in the call) … from=M` |
| F7/F8 | `Inbound CallAccept … from=M`, later `call control dropped (sender not in the call) … from=M`, no `participant lost connection … who=M` | — |

## The principle

**One authority per fact; its own repair path carries it; nothing is dropped silently; every mismatch is noticed
cheaply and heals.**

**No field logs.** The product collects none, so a field case cannot be read after the fact: a mismatch has to heal by
itself, and what it cannot heal has to show on the screen (an "Unverified" or "Can't hear" tile is something a user
can report). The log lines below are for the lab, the test bed and a developer's own devices.

| Fact | Authority | Travels as |
|------|-----------|-----------|
| Who is in the group | The owner's signed statement, and the signed changes valid under it | The statement and changes themselves (any member hands them on; the signatures prove them) |
| Who is in the call | Each person for themselves (join, leave, decline); the owner and admins for a guest's removal (V062 3); the key's coordinator for "gone" (it rotates the key) | Their own messages, the coordinator's roster with the rotated key, and the removed set inside every key, invite and roster (MC007) |
| Whether a guest is a guest | The group's list (above) | The group's catch-up, started by the caller's copy state in the invite (MC002) |
| What this device hears | This device | Nothing: it is local (MC004) |

## The test bed

The cases above are about who received which message. They are tested where messages can be withheld: an N-device
group and call in one process (the calls hub tests' fakes, the conversation hub's roster stores), with a switchboard
that drops, delays or reorders a message by kind, sender and receiver. After the scenario settles, every device must
agree on:

1. the group's list (the same statement epoch and changes, the same members);
2. the call's Joined set;
3. the call's key epoch;
4. the streams each device plays, which are exactly its Joined others;
5. no unexplained drop (every refusal has its log line and a repair under way).

The field case is the first scenario, red before the fixes with the symptoms above. Then the same invariants over
seeded random drops (the seed in the failure, so it replays), unit tests per rule, and a lab scenario in which one
node misses an add (the real stack; the lab shows no screens).

## A guest's removal and the key (MC007)

**Requirement.** Nobody holds a call's key without the removals that key was rotated for. Who holds the key then
follows who the call shows as in, for a removed guest; the other cases are listed below.

**On the wire** (additive, both optional; released builds read named keys only and ignore them):

| Field | On | What |
|-------|----|------|
| `removed: [{identity, epoch}]` | `call_media_key`, `call_invite`, `call_roster` | Every entry this device holds for the call |
| `readmitted: [{identity, epoch}]` | the same | Every lift this device holds: an invite afresh of a removed guest, naming the entry's epoch |

Per identity a device keeps the newest entry epoch and the newest lift epoch; the identity is removed while the entry
is newer. Merging is a max per identity, so order and repeats do not matter, and nothing is lost by absence.

**Where it is read and written** (calls only; the group's list is read through the existing standing port, MC002 3):

- *Made:* applying a `call_remove` (an entry at the held epoch plus one); an invite afresh of a `Removed` guest (a lift
  at that guest's entry epoch).
- *Carried:* every key the exchange sends (`Send`, `SendCurrent`, `ForInvite`, the resends) and every roster and invite,
  each with the whole set as it stands at sending.
- *Taken:* from a sender in the call who is a member by this device's copy; merged; then each entry that is removed
  and names a row labelled a guest marks it `Removed` (the existing removal: key gate, coordinator rotation). A lift
  that takes an identity out of the set lifts its `Removed` row, so the guest may join again; today only the
  inviter's own device does that.
- *Bounded:* 32 identities with entries and 32 with lifts per call.

**The direct pair's doorway** takes a hello only under the current epoch, or the previous one within the key ring's
3 s grace after a rotation, and only from a peer the key gate allows. Today it loads whatever epoch the hello names
that this device still stores.

**Not covered here** (each would be its own decision):

- Declined and missed invitees hold the key their invite carried, by design, so they can join later (V053).
- The hop admits by attach, not by key, until the relay's attach credential is bound to the epoch (a later feature).
- An unlinked device holds the key until the coordinator's device has the newer account card (v0.48.2 rotates then):
  the window is that card's delivery delay.

## Wire compatibility

Released builds keep the wire: new fields are optional and ignored by older devices, and no
message an older device sends is refused for lacking them. Against an older device the old behaviour holds on its
side (it still filters by its own copy); a mixed-version call is a lab scenario before each phase lands.

## Open questions

- MC004 with V053's wait alone (accepted with MC004; the test bed confirms it): a device that hears nobody, but whose coordinator still hears everyone, is that one
  device's path; its "alone" is judged by V067 8 (everyone at once, frames that never open), unchanged. Confirm in the
  test bed before MC004 lands.
