# node_invite

**Tier:** contract

An invite to a node relay, between the relay's owner and a contact it invites: one opening, a line in the 1:1 chat
([MESSAGE_CATEGORIES](../architecture/MESSAGE_CATEGORIES.md)), built in `delivery/RelayInviteFact.h`. Nothing else
travels between the apps: the relay holds membership (pp-specs NODE_RELAY_RECORDS.md § Membership). It replaces the
control-lane kinds `relay_invite`, `relay_invite_ack` and `relay_invite_end`: the 1.2 release candidates carry them,
which is why it takes a new name. No compatibility with them is kept; their names are retired (MK001).

## The message

A System message, `content_type` System, with the payload every system message has:

```json
{"control_type": "node_invite", "detail": "<the opening, as a JSON string>"}
```

The opening:

| Field | Type |
|-------|------|
| `relay_id` | the relay id, hex |
| `invitee` | the invitee's account id |
| `owner` | `{"state": "issued", "version": 1}`: fixed; v0.46.0 reads an opening by it |
| `invite` | the signed invite (`RelayInviteToJson`, pp-specs NODE_RELAY_RECORDS.md) |
| `link` | the relay's link text (pp-specs LINK.md); its relay id is the invite's |

`text` is the fallback an older app shows: "Node invitation. Update the app to see it."

It goes on the chat stream of the 1:1 chat between the two accounts (the private chat when there is one, else the
public one): a line in both chats, news for the invitee (a preview, a wake), held and retried as any message, resent
after a restart. The owner's other devices file it as a sent copy. A new invite to the same invitee is a new opening
(a newer `issued_at`).

v0.46.0 also sent later states (a renewal, an end, an answer) on the control lane. They are no longer sent; one that
still arrives (its detail has no `invite`) is taken and dropped.

## Receiving

- The sender rule is a contact (not blocked); the audience is the contact only.
- The opening is taken from the account the invite names as its provider, the invite checked under that account's
  kept key, naming us. It keeps the invite (`ReceivedInvite`: the invite, its link), the newest per relay, which
  `PendingRelayInvites` lists while it is live, not put off here and its relay not added.
- An invite is live until its own `expires_at`, and no longer than 90 days and 5 minutes from when this device took it
  (`ReceivedInvite::ends_at`; pp-specs programs/outside-time, rule 2b). One kept before `ends_at` was noted goes by its
  own end. The newest is the one with the latest `issued_at`. One whose `issued_at` is more than 5 minutes ahead of this
  device's clock is taken, since its relay judges it at the Join, and holds its owner to nothing: it gives way to the
  next that comes (rule 2c). The owner's other devices keep an invite from its opening row by the same two rules.
- The invitee's row is marked as its own to answer (`to_us` in the stored payload, never on the wire) and offers two
  chat actions, `accept_node_invite` (Join) and `decline_node_invite` (Not now), each with `relay_id`, while its line
  is open.

## The lines

Each device marks its own row (`line` in the stored payload: `joined`, `not_now` or `ended`; never on the wire). The
owner's line: waiting → joined → ended.

- **Joined:** the owner's app reads its relay's member list (`owner-members`, pp-specs OWNER_STATUS.md: one signed
  call per relay, every page) in the relay check it already runs (at start, on a contacts change, and every 6 hours),
  when the person looks (the relay's invites listed, or the chat with the invitee opened: each relay at most once per
  3 minutes, off the caller's thread), and whenever the app reads the list itself. An invitee listed as a member is
  joined; one not listed has not registered. A relay from before the call (`relay_upgrade_required`) is not read: its
  lines stay as they are until the node is updated.
- **Every device of the owner** keeps the invite from the opening row it holds: its own, or the sent copy another
  device of ours sent (`RelayInvites::OnOwnOpening`; relay id, invitee, issued and expiry, the relay's link). Nothing is
  synced: each reads the same list from the relay itself, reaching a relay it does not list at the opening's link.
- **Ended:** the owner revoked it (the relay's signed `invite-revoke`), or it ran out unjoined. Where the relay is not
  reached, a line that ran out unjoined, as far as the device knows, ends by its clock; the device keeps the invite
  until the relay says who joined: a member's line then reads joined again, and the member can be revoked meanwhile.
  The device that revoked ends its line at once; every other device of the owner ends it at its next read, where the
  relay lists the account `revoked` (the operator's removal shows the same way). An invite issued after that
  registration (invited again) is a new one: it waits until the account registers with it. The invitee's line reads
  ended when its relay says `"membership": "revoked"` on a `poll_inbox`, `pay-quote` or status answer: the relay goes
  at once, as for a provider's `receipt_revoked`.
- **Each invite is judged by itself:** what becomes of one is no word on a newer one. A revoke ends the invites the
  device held when it was made; one that came since (another device of the owner sent it) stays, to be revoked by
  itself. An invite given while a revoke of the same account is on its way to that relay is issued once the relay has
  answered, and refused when that takes longer than 30 s. An invite is signed later than the last one to that account
  the device holds and, while the app runs, than its last revoke of theirs there; a revoke is signed later than the
  invite it ends. Only where the device's clock is behind the one before by more than the 5 minutes a relay allows is
  it signed at the clock's time.
  `"membership": "revoked"` speaks of the registration the relay holds, so it ends the invites up to the one this device
  last registered there with (`OurNodeRelay::joined_by`, kept on this device), and none when this device has not
  registered there since it added the relay. An invite given since stays, and the account joins with it. An answer
  speaks of when it was asked: a registration the relay took meanwhile is not what it says was revoked. For a relay kept
  before `joined_by` was noted, that invite is the one held when the list is first read; with none held, every invite to
  it ends.
- **Not now:** the invitee's choice hides the card on that device only. Nothing is sent; the owner's line stays
  waiting until the invite runs out.

There is no "declined" on the owner's line and no renewal: an invite lasts its 90 days, and a member stays while its
registration is held.

## Stale-safe

A device whose card still offers Join after a revoke (the relay told it nothing yet) asks the relay first (the pay
status, the invite with it): `invite_required` means it no longer takes the invite, and so does an invite no longer
live here ([Receiving](#receiving)). The Join is then refused at once with `relay_invite_ended`, nothing is added, the invite is dropped and
the line reads ended; the line of an earlier invite the account is in by stays joined while the relay is listed. A
relay not reached does not stop the Join: adding the relay meets it there.

## Reading the rows

The rows hold data, never words: the app words them in its own language, dates included. The app reads a row with
`ReadNodeRelayLine` (`delivery/types/NodeRelayLines.h`), which gives:

- the kind (invite, pay card, payment seen, paid time ending, node stops);
- the relay id and the owner account;
- for an invite: the invitee account, whether it came to us, this device's mark (waiting, joined, not now, ended) and
  when it runs out;
- for a card: its state (pending, seen, credited, expired), the amount, received and seen (decimal strings) and the
  network, and whether something is left to pay;
- the dates, as UTC Unix ms: `until` (payment seen, paid time ending) and `ends_at` (node stops).

The control types and the chat actions' types are constants there (`node_relay_line`); the actions carry no label. The
owner's line carries its delivery state as any message row. The opening's `text` is its wire fallback for older apps,
not a line to show.

## The invitee's Local lines

In the invitee's 1:1 chat with the owner, never sent (`delivery/RelayPayLines.h`), written where the pay status, a
quote or the relay's offers are read, only for a fact the chat does not hold, each with a deterministic id
(`LocalLineId(type, "<relay id hex>-<subject>")`). They have no `text`.

| Type | Subject | Data | Actions |
|------|---------|------|---------|
| `relay_pay_card` | the quote's reference; updated in place as its state moves | state, amount, received, seen, network, payable | `pay_node_relay` while something is left to pay |
| `relay_pay_seen` | the paid or admitted time | `until` | — |
| `relay_pay_ending` | the paid time, with less than 7 days left | `until` (the app counts the days left) | `pay_node_relay` |
| `relay_node_stops` | the owner's end notice's date | `ends_at` | — |

They are account-scoped: every device of the account reads the same answers from the relay (the status is the
account's newest quote), so every device that reads writes the same lines. A device that never reads them shows none.
The ending line stores the end, never the days left, so it is the same line on every device.

A relay we joined whose quote or status answer says `"membership": "revoked"` writes no line: it goes at once, as on a
`poll_inbox` answer.
