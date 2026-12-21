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
- The invitee's row is marked as its own to answer (`to_us` in the stored payload, never on the wire) and offers two
  chat actions, `accept_node_invite` (Join) and `decline_node_invite` (Not now), each with `relay_id`, while its line
  is open.

## The lines

Each device marks its own row (`line` in the stored payload: `joined`, `not_now` or `ended`; never on the wire). The
owner's line: waiting → joined → ended.

- **Joined:** the owner's app reads its relay's `account_card` for each invitee not yet joined (over Amp, body
  `{"account_id": …}`; not registered until the invitee registers), in the relay check it already runs (at start, on a
  contacts change, and every 6 hours). The invitee's line reads joined once it joined there.
- **Ended:** the owner revoked it (the relay's signed `invite-revoke`), or it ran out unjoined. The invitee's line
  reads ended when its relay says `"membership": "revoked"` on a `poll_inbox` answer: the relay goes at once, as for a
  provider's `receipt_revoked`.
- **Not now:** the invitee's choice hides the card on that device only. Nothing is sent; the owner's line stays
  waiting until the invite runs out.

There is no "declined" on the owner's line and no renewal: an invite lasts its 90 days, and a member stays while its
registration is held.

## Stale-safe

A device whose card still offers Join after a revoke (the relay told it nothing yet) asks the relay first (the pay
status, the invite with it): `invite_required` means it no longer takes the invite, and so does an invite past its
`expires_at`. The Join is then refused at once with `relay_invite_ended`, nothing is added, the invite is dropped and
the line reads ended. A relay not reached does not stop the Join: adding the relay meets it there.

## Text keys

The words are the app's:

| Row | Key ({name}) |
|-----|--------------|
| The owner's, waiting | `node_invite.sent` (the invitee) |
| The owner's, joined or ended | `node_invite.sent_joined`, `node_invite.sent_ended` |
| The invitee's, waiting | `node_invite.received` (the owner) |
| The invitee's, joined, put off or ended | `node_invite.joined`, `node_invite.declined`, `node_invite.ended` |
| The actions | `node_invite.action.join`, `node_invite.action.not_now` |

The owner's line carries its delivery state as any message row.

## The invitee's Local lines

In the invitee's 1:1 chat with the owner, never sent (`delivery/RelayPayLines.h`), written where the pay status, a
quote or the relay's offers are read, only for a fact the chat does not hold, each with a deterministic id
(`LocalLineId(type, "<relay id hex>-<subject>")`):

| Type | Subject | Key | Actions |
|------|---------|-----|---------|
| `relay_pay_card` | the quote's reference; updated in place as its state moves | `node_pay.card.pending`, `.seen`, `.credited`, `.expired` ({amount}, {network}, {name}) | `pay_node_relay` while something is left to pay |
| `relay_pay_seen` | the paid or admitted time | `node_pay.seen` ({until}, {until_ms}) | — |
| `relay_pay_ending` | the paid time, with less than 7 days left | `node_pay.ending` ({until}, {until_ms}: the view counts the days left) | `pay_node_relay` |
| `relay_node_stops` | the owner's end notice's date | `node_pay.node_stops` ({name}, {on}, {on_ms}) | — |

They are account-scoped: every device of the account reads the same answers from the relay (the status is the
account's newest quote), so every device that reads writes the same lines. A device that never reads them shows none.
The ending line stores the end (`until`), never the days left, so it is the same line on every device; the view counts
the days from `until_ms` when it shows it.
