# node_invite

**Tier:** contract

An invite to a node relay, between the relay's owner and a contact it invites: one state Fact
([MESSAGE_CATEGORIES](../architecture/MESSAGE_CATEGORIES.md)), built in `delivery/RelayInviteFact.h`. It replaces
the control-lane kinds `relay_invite`, `relay_invite_ack` and `relay_invite_end`: the 1.2 release candidates carry
them, which is why it takes a new name. No compatibility with them is kept; their names are retired (MK001).

## The message

A System message, `content_type` System, with the payload every system message has:

```json
{"control_type": "node_invite", "detail": "<the Fact, as a JSON string>"}
```

The Fact:

| Field | Type | When |
|-------|------|------|
| `relay_id` | the relay id, hex | always |
| `invitee` | the invitee's account id | always |
| `owner` | `{"state": …, "version": n}` | the owner's message |
| `invite` | the signed invite (`RelayInviteToJson`, pp-specs NODE_RELAY_RECORDS.md) | `owner.state` issued or renewed |
| `link` | the relay's link text (pp-specs LINK.md); its relay id is the invite's | with `invite` |
| `answer` | `{"state": …, "version": n}` | the invitee's message |

The subject is (`relay_id`, `invitee`). Each message carries its sender's field only. The owner's states: `issued`,
`renewed`, `ended`, `revoked`; the invitee's: `accepted`, `declined`. Each author raises its own `version` (from 1)
with each change; a receiver keeps the highest per field (at one version the greater state word). An `issued` with a
higher version is a new invite: it asks again (a kept answer is dropped); a `renewed` keeps it.

`text` is the fallback an older app shows: "Node invitation. Update the app to see it."

## Carriers

- **The opening** (`owner.state` = `issued`): the chat stream of the 1:1 chat between the two accounts (the private
  chat when there is one, else the public one): a line in both chats, news for the invitee (a preview, a wake), held
  and retried as any message, resent after a restart, mirrored to the owner's other devices.
- **Every later state** (`renewed`, `ended`, `revoked`, an `answer`): the control lane, kept the relay's full window,
  taken at any age within it, to the other account's devices and to the sender's own other devices (the kind's audience
  is both: the owner's other devices see the end and the answer, the invitee's stop offering Join). An app that does not
  know the kind drops it unseen. It has arrived once the relay took both copies; the sender keeps a mark per field
  (`IssuedInvite::owner_handed`, `ReceivedInvite::answer_handed`) and at a start sends a state whose mark is behind once
  more (`RelayInvites::Resume`; a renewal carries the same invite, signed again). A revoke is kept, no longer listed,
  until it is handed over.

## Receiving

- The sender rule is a contact (not blocked); our own account too, for a state another device of ours sent.
- An owner's field is taken from the account the invite names as its provider, the invite checked under that
  account's kept key, naming us. `issued` and `renewed` keep the invite (`ReceivedInvite`: the invite, its link, the
  owner's field, our answer), which `PendingRelayInvites` lists while it is live, unanswered and its relay not added.
  `ended` and `revoked` drop it, and the relay when we added it.
- An answer is taken from the invitee only, kept beside our issued invite (`IssuedInvite::answer`); our line takes it
  on every device of the owner's.
- From another device of ours: the owner's field updates the issued invite this device keeps, if any (a revoke drops
  it), and our line; our answer is kept beside the received invite (no Join offered here) and marks our line. The
  device that sent it hands it over; this one never sends it again.
- The invitee's row of the opening is marked as its own to answer (`to_us` in the stored payload, never on the wire)
  and offers two chat actions, `accept_node_invite` (Join) and `decline_node_invite` (Not now), each with
  `relay_id`, while the invite is live and unanswered.

## Stale-safe

A device that missed a later state (it was away past the relay's window, or its app does not read the lane kind)
still shows the opening's Join. A
Join first asks the relay (the pay status, the invite with it): `invite_required` means it no longer takes the invite
(ended or revoked), and so does an invite past its `expires_at`. The Join is then refused at once with
`relay_invite_ended`, nothing is added, the invite is dropped and the line reads ended. A relay not reached does not
stop the Join: adding the relay meets it there.

## Lines

Text keys (the words are the app's):

| Row | Key ({name}) |
|-----|--------------|
| The owner's, waiting | `node_invite.sent` (the invitee) |
| The owner's, answered or ended | `node_invite.sent_joined`, `node_invite.sent_declined`, `node_invite.sent_ended` |
| The invitee's, waiting | `node_invite.received` (the owner) |
| The invitee's, answered or ended | `node_invite.joined`, `node_invite.declined`, `node_invite.ended` |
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
