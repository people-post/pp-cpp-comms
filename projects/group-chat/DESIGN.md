# Group chat — design specification

<!-- Moved here from the app's repo, 2026-12-12; earlier history is there. -->

The engine's design: membership, roles, the wire, ingest, the roster check and open groups. What the user sees of a
group (screens, copy, the picker, the invite card, the settings) is the app's, and so are the SQLite tables behind the
stores. Decisions: [DECISIONS.md](DECISIONS.md) (G001–G023); normative wire:
[WIRE.md](../../modules/conversation/docs/WIRE.md). Cross-project (the app's repo): chat-storage D076 / D089 /
D095, e2e E022 / E024.

Maturity tags: unmarked items ship in the first group slice; **`[later]`** next; **`[future]`** deferred.

---

## Architecture overview

The engine is the `conversation` module (`modules/conversation/`, namespace `pp::conversation`): the group's model and
its store ports, the owner's statement and the changes on it, the rules that compute a roster, the member check,
invites, links and the receive steps; its workflows are in `conversation/hub/`. Messaging fills what they send and
carries a group's chat (the copies and their codec, mentions); delivery puts it on the wire. The app holds the screens
and implements the store ports.

```mermaid
flowchart TB
  subgraph app [The app]
    UI[Screens and copy]
    Sql[SQLite stores]
  end
  subgraph messaging [messaging]
    Facade[ConversationsFacade]
    Hub[ConversationsHub]
    HubMsg[HubGroupMembershipMessaging]
    MDO[MeshDeliveryOrchestrator]
    RRP[RelayReceivePipeline]
    GEC[GroupE2ePayloadCodec]
    Mention[MentionAlert]
  end
  subgraph convhub [conversation/hub]
    GMW[GroupMembershipWorkflow]
    GILW[GroupInviteLinkWorkflow]
    GIB[GroupInviteBatch]
    MFU[MembershipFollowUp]
    IGMM[IGroupMembershipMessaging]
  end
  subgraph conv [conversation]
    Gate[GroupInviteGate]
    TRP[ThreadReceivePipeline]
    IM[InboundMembership]
    Apply[GroupMembershipApply]
    Codec[GroupMembershipCodec]
    Sync[GroupRosterSync and its family, codec]
    Rules[GroupRosterRules]
    Change[GroupChange]
    Stmt[GroupRosterStatement]
    Perm[GroupPermissions]
    Link[GroupInviteLink, GroupLinkJoin and its family]
    Ports[IGroupRosterStore, IGroupInviteLinkStore]
  end
  subgraph delivery [delivery]
    Outbox[DeliveryOutbox]
    Out[OutboundMessage, RelayStreamKey]
    Spans[TextSpans, ChatPayloadCodec]
    Sender[InboundSender]
  end
  Calls[calls: InLiveCallWith]
  UI --> Facade
  Facade --> GMW
  Hub --> GMW
  Hub --> GILW
  Facade --> GIB
  GIB --> GMW
  GMW --> IGMM
  GILW --> IGMM
  HubMsg -.fills.-> IGMM
  HubMsg --> MDO
  MDO --> GEC
  MDO --> Outbox
  MDO --> Out
  MDO --> MFU
  MFU --> GMW
  RRP --> TRP
  TRP --> Sender
  TRP --> IM
  IM --> Gate
  IM --> Apply
  IM --> Codec
  IM --> Sync
  GMW --> Sync
  GILW --> Link
  Sync --> Rules
  Rules --> Change
  Rules --> Stmt
  Rules --> Perm
  Mention --> Ports
  GMW --> Ports
  IM --> Ports
  Sql -.implements.-> Ports
  Calls -.InLiveSessionFn.-> Gate
  GEC --> Spans
```

- **Sending.** A membership act (`GroupMembershipWorkflow`: make a group, invite, accept, remove, leave, the
  statement, roles and the preset, dissolve, the member check; `GroupInviteLinkWorkflow`: links; `GroupInviteBatch`:
  a batch of invites) goes out through `IGroupMembershipMessaging`, which messaging's hub fills over its delivery
  orchestrator: a direct message, the control lane, our own devices, our cards. A group message is
  `GroupE2ePayloadCodec`'s copies, one per member device, through delivery's outbox.
- **Receiving.** Messaging's `RelayReceivePipeline` routes a chat copy to `ThreadReceivePipeline`, which checks the
  sender (`InboundSender`), opens the copy (a group copy through `IGroupCopyReader`), runs the timeline step and the
  membership step (`InboundMembership`: invites through the gate, the owner's events, changes, join bundles, the
  dissolve), and stores the row; what the hub then sends follows (`FollowUpMembershipAfterIngest`). The member check
  and link joins ride the control lane (`GroupRosterSyncFamily`, `GroupLinkJoinFamily`).
- **Rules.** A roster is the latest owner statement plus the held changes (`group_roster_sync::ApplyView` over
  `ComputeRoster`); who may do what is `GroupAllows`.

**Two authority domains:**

| Domain | Mechanism |
|--------|-----------|
| Membership / roster | The owner's signed statement and the signed changes on it (G012, G018); monotonic `roster_epoch` |
| Message ordering | Per-sender `sender_seq` numbered in each pair (G010); relaxed ingest (D046) |

---

## Roles and permissions

Built with o1 (G017): the earlier `PermissionFlags` and the `invite_policy` / `history_visibility` fields of
`group_policy` were removed; one function answers every check.

### MemberRole

| Value | Notes |
|-------|-------|
| `owner` | One per group; the statement's signer |
| `admin` | Any number, appointed and demoted by the owner |
| `member` | Default for non-owner; anyone an `add` brought in |

### Presets and GroupAllows

`GroupPreset` `open` (default) or `managed`, in the owner's statement. `GroupAllows(action, actor role, preset, target
role)` (`modules/conversation/GroupPermissions.h`) is the table of [G017](DECISIONS.md#g017--open-groups-roles-and-two-presets):
Open lets any member invite, make links, bring a guest into the group's call and rename; Managed lets admins and the
owner. Removal (members only for an admin), re-admit, removing a guest from the call and `@everyone` are the owner's and
admins'; roles, the preset, transfer and dissolve the owner's; leave anyone's but the owner's. The change rules
(`GroupRosterRules`), the workflows and the mention check all ask it.

---

## Membership event wire schema

Delivered as **`ChatPayload` system messages** (`content_type=system`) with `control_type` and JSON `detail`, or as
**direct-thread invite cards** to the invitee before they join. The full list and the roster's fields:
[WIRE § Membership controls](../../modules/conversation/docs/WIRE.md#membership-controls).

### Event types

| control_type | Signer | detail JSON (required fields) |
|--------------|--------|-------------------------------|
| `group_invite` | the inviter (G019) | See InvitePayload |
| `group_invite_accept` | invitee | `{ "invite_nonce", "group_id" }` |
| `group_invite_decline` | invitee | `{ "invite_nonce", "group_id" }` |
| `member_joined` | owner, or the inviter for the join bundle (G019) | `{ "group_id", "member_identity", "role", "roster_epoch", "members"? }` — `members`: the roster, `[{ "member_identity", "role", "card"? }]`; `card` is the member's card as the sender keeps it (the members get the newcomer's, the newcomer everyone's, ~128 KB at most). Receivers keep a card only for its own row once it proves itself, and store the event without the cards (as does the owner's copy) |
| `member_left` | member | `{ "group_id", "member_identity", "roster_epoch" }` — no longer sent since G018 (a leave is a signed change) |
| `member_removed` | owner | `{ "group_id", "member_identity", "roster_epoch", "by" }` |
| `owner_transferred` | owner | `{ "group_id", "new_owner_identity", "roster_epoch", "leave_previous"? }` |
| `group_renamed` | owner | `{ "group_id", "title", "roster_epoch", "title_version" }` — the owner bumps `title_version` per rename; receivers apply only a newer one, within reach of the statement's (G018 R4); renames do not move `roster_epoch` |
| `group_forked` | actor | See ForkPayload |

### InvitePayload

```json
{
  "group_id": "group:550e8400-e29b-41d4-a716-446655440000",
  "group_title": "Weekend hike",
  "inviter_identity": "account:abc123",
  "invitee_identity": "account:def456",
  "invite_nonce": "uuid",
  "roster_epoch": 1,
  "expires_at": 1735689600000,
  "actor_role": "owner",
  "owner_identity": "account:…",
  "member_count": 4,
  "context": "call",
  "call_id": "call:…"
}
```

**Delivery:** encrypted direct message to the invitee (`route.kind=direct`, `channel=e2e_public`) containing the system
payload; the invitee accepts, declines or blocks. `owner_identity` (omitted when the inviter is the owner) and
`member_count` since G019; `context` / `call_id` only on an invite made during a call (G022).

**Lifecycle:** `pending` → `accepted` | `declined` | `expired` | `blocked`

### ForkPayload

```json
{
  "source_group_id": "group:…",
  "new_group_id": "group:…",
  "new_group_title": "…",
  "selected_identities": ["account:a", "account:b"],
  "history_mode": "fresh",
  "fork_message_id": null,
  "actor_identity": "account:…",
  "roster_epoch": 2
}
```

v1: `history_mode` is always `"fresh"`. v1.1: `"copy_to_fork_point"` with non-null `fork_message_id`.

---

## Invite spam controls

### The invite policy: `group_invite_policy`

| Value | Behavior |
|-------|----------|
| `everyone` | Accept invites from any verified sender (default since 2026-11-11) |
| `contacts_only` | Reject if inviter not in local contacts (except an invite from our live call, G022) |
| `nobody` | Reject all inbound group invites |

`GroupInvitePolicy` (`modules/conversation/types/GroupTypes.h`). The app keeps the profile's setting and hands it to
the gate (messaging's `HubPolicyPrefs`, `GroupInviteGate::SetInboundPolicy`).

### Enforcement layers

1. **`GroupInviteGate::AllowsInboundInvite`** — checks the policy and a blocked inviter (`InviterStanding::Blocked`,
   people's to say)
2. **Rate limit** — max 20 pending invites per 24h (`GroupInviteGate::kMaxPendingInvitesPerDay`, counted by the store's
   `CountPendingInvitesSince`)

Separate from 1:1 DM blocking: a contact may DM but not spam group invites. The third layer, Decline / Block inviter on
each invite, is the app's (G007).

---

## Group wire envelope (D095)

### Route

```json
{ "kind": "group" }
```

No `channel` field on group routes (sign bytes use `channel=0xFF` per E014), and no `group_id` (G018 item 7): the
relay can read the envelope, so the group id rides inside each copy's ciphertext.

**Group copy plaintext:** `group_copy_version`, `group_id`, `statement_epoch`, `changes_hash`, then the message's
ChatPayload (`GroupE2ePayloadCodec::EncodeCopyPlaintext`; [WIRE § Group copy plaintext](../../modules/conversation/docs/WIRE.md#group-copy-plaintext)).
Inside the AEAD rather than in its associated data: the receiver must read the group id without knowing it, and AAD it
cannot rebuild would mean trying each group shared with the sender. The AEAD authenticates it and the signed copy hash
covers the ciphertext, so the copy stays bound to its group. Version 2 (o2) added `statement_epoch` and `changes_hash`
(G018 item 5).

### Body — N ciphertexts

One record per member account, a copy per member device, each sealed in that device pair's `e2e_public` session
(E022 / E024; the envelope's `copies[]` are the app's wire contract). The first sketch carried them as
`body.e2e.member_payloads`, a map of member identity to AEAD blob (G008).

Sent as one envelope per member, keyed by the member's account, each delivered like a direct message
(`DeliveryOutbox`): over a live link to one of the member's devices, else the relay to the member's Account ID. A
member with neither is marked unreachable; the row is marked once any copy is out.

Direct tiers continue using `payload_b64` only.

### Stream id

Opaque: `v1:g:` + hex(BLAKE2b-128(LenUtf8 of `pp-browser:group-stream-v1`, group id, lower account, higher account)) +
`:from:{sender_device}` (G018 item 7; delivery's `BuildGroupRelayStreamKey`, `modules/delivery/types/RelayStreamKey.h`;
normative in the app's wire contract, as the relay reads it). One per member and sending device: the relay stores one
row per (sender, stream, index), so copies of one message to different members must not share a stream (until
2026-10-23 they did, and only the first member's copy was kept), nor two devices of one sender. Both accounts' devices
compute it; the relay cannot, and with the pair in the hash Alice→Bob and Alice→Carol in one group look unrelated. No
epoch, unlike the first sketch of G018 item 7: since M022 a record carries copies for several device pairs, each at its
own epoch, and the stream was already epoch-free (`v2:group:{group_id}:{member}:from:{device}`, retired). Still
visible: that a record is a group copy (`v1:g:`, and `route.kind`).

---

## Storage

A device keeps its groups behind `IGroupRosterStore` (`modules/conversation/types/IGroupRosterStore.h`): each group's
metadata (owner, title and its version, preset, the held statement, its sync state: active, checking, removed,
dissolved), its roster (members with role, `joined_at`, `added_by`), pending invites both ways, the sends a dissolve
still owes (written in the same transaction that ends the group, `EndGroup`), the changes held and not yet folded
(`StoredGroupChange`), and each group's numbering (its send target, the members' pair numbering). A read-then-write of
a roster holds `LockForUpdate`; `SetOnChanged` fires after any change (the account locker republishes on it). An invite
link's secret, kept to show the link again, is behind `IGroupInviteLinkStore`. The app's storage implements both; the
conversation's `InMemoryGroupStores` is for tests, and `GroupRosterConformance` is the contract both pass.

---

## Inbound ingest

1. If `route.kind=group`: hard-reject a blocked sender, or one in no group with us (the roster, before reading)
2. Verify signature (sender identity)
3. Decrypt this device's copy; read the group id it names (G018 item 7)
4. Hard-reject unless both the local account and the sender are on that group's roster (same outcomes as when the
   route named the group)
5. Classify seq (relaxed ingest default — D046)
6. Append to group thread; update sync_state

**Invite handshake:** Invite records **pending only** — the invitee is not an encrypt target until commit. Invitee Accept/Decline send `group_invite_accept` / `group_invite_decline` DMs back to the inviter. Owner ingest of accept requires an invite this device issued (pending rows carry their direction), for the group the accept names, which this device owns, not expired; it upserts the member, bumps its own `roster_epoch` by one, then publishes owner-signed `member_joined` to all active members (G006 commit; a member's or admin's accept signs an `add` instead, G019). An accept for an invite already accepted adds no one (a member removed since, or one who left, needs a new invite). An inbound `group_invite` is recorded only when its signed sender is the `inviter_identity` and the local account the `invitee_identity`, and — for a group already known locally — only from that group's owner while we are not a member; a stored invite is never rewritten by another with the same nonce. Group messages are dropped unless both the local account and the (non-blocked) sender are on the local roster. Peers apply `member_joined` (owner + epoch gates) as the roster source of truth. Decline clears pending only. Pending invites store `group_title` / `roster_epoch` so Accept can seed local `group_metadata`. On Accept, the invitee also upserts the inviter as `Owner` and self as `Member` locally so member→owner fan-out works before `member_joined` arrives. Closing a group session dismisses local membership (and clears `group_targets`) so inbound group traffic hard-rejects instead of recreating the thread with an unread.

**Leave / transfer / prune (G009):** Member close fans out its leave (a signed change since G018) then deletes the local thread. Owner close with others picks a successor and fans out `owner_transferred` with `leave_previous: true` (one DM applies succession + removes the old owner). After six hand-overs only one past owner can be the successor (G027). An owner may instead dissolve the group for everyone (G016, `group_dissolved`; a solo owner dissolves with nothing to send). Ingest rejects `member_left` from a recorded owner and requires monotonic `roster_epoch`. Send/encrypt failure marks members unreachable; owner may remove via `member_removed` fan-out. No automatic second owner.

**Auto-create:** on accepted invite / first valid `member_joined` for local identity.

---

## Out of scope (explicit)

- MLS / sender-keys tree
- Relay-side encrypted fan-out
- Multi-device seq coordination (D074)
- End-to-end encrypted roster on relay
- Copy-to-fork-point history (v1.1)

---

## Restore and roster sync (proposed, 2026-10-25)

Status: G010–G013 implemented (2026-10-29; G014 separate); the shipped wire is in [WIRE § Owner-signed roster](../../modules/conversation/docs/WIRE.md#owner-signed-roster), and the groups an account keeps across devices and restores ride in its account locker (the app's contract; the local backup named below is retired — the app's multi-device M023); the sketches below are the proposal as accepted. Found on devices 2026-10-25: a device restored from the local account backup, or a member who lost the group and is re-invited, restarts its own group `sender_seq` at 1 in its old epoch (AcceptInvite seeds `group_targets` with 1, 1), so peers silently drop its first messages. Same mechanism as the 1:1 bug fixed in 3cf0a14c8, which covers Direct threads only. The client team (Kenneth) was adding groups to the local backup (backup v3: per-group metadata, roster as identities, own `session_epoch`; no seq, no history) and a group members screen where the owner can add, remove and re-invite. The pieces below needed the protocol owner.

### Numbering per pair (G010, G011)

A member only ever receives its own copy, so each copy is a pairwise e2e_public message numbered in the pair: `session_epoch` = the pair's session epoch (its key, too), `sender_seq` = our count for this group in that pair (`group_member_seq(group_id, member_identity, session_epoch, next_seq)`, a new pair epoch starts it at 1; kept when we leave, so a re-join continues it). A device that lost its counts (restore, *Reset chats*) has its pair sessions marked `restart_pending`: the first send to that member — 1:1 or group copy (`StartNextPairEpochIfRestored`) — moves the pair to its next epoch from seq 1 with a fresh session opener, and the peer follows (D014). Receivers tell senders apart per (thread, epoch, sender). A member removal changes no numbering: the removed member simply gets no copy. Linked devices: the pair is a device pair (the app's multi-device M021) — one copy per member device, numbered there.

### roster_statement (G012)

```json
{
  "group_id": "group:…",
  "roster_epoch": 7,
  "members": [{ "identity": "account:abc", "role": "owner", "joined_at": 1735689600000 }],
  "owner_signature": "<base64, over the canonical encoding of the fields above>"
}
```

Sent with every roster event (`member_joined`, `member_left`, `member_removed`, `owner_transferred`) as an added `roster_statement` field in `detail`; members store the latest.

### group_roster_request / group_roster_reply (G013)

```json
{ "control_type": "group_roster_request", "detail": { "group_id": "…", "request_id": "uuid", "roster_epoch": 5 } }
{ "control_type": "group_roster_reply",   "detail": { "group_id": "…", "request_id": "uuid", "roster_statement": { … }, "removed": false } }
```

Request goes to the owner and all members in the backup roster. Reply: any member may send its stored statement; `removed=true` (with the latest statement, if any) when the replier knows we are no longer a member. Both ride the control lane ([WIRE § Roster sync on the control lane](../../modules/conversation/docs/WIRE.md#roster-sync-on-the-control-lane)): bookkeeping between two devices, never stored, and an account copy carrying the sender's card, which a restored asker no longer keeps.

### group_invite_refused (G014)

```json
{ "control_type": "group_invite_refused", "detail": { "group_id": "…", "invite_nonce": "uuid", "reason": "group_full" } }
```

Signer: owner. Invitee drops the pending local group and shows the refusal.

### group_dissolved (G016)

```json
{ "control_type": "group_dissolved", "detail": { "group_id": "…", "roster_statement": { …, "roster_epoch": 6, "dissolved": true } } }
```

Signer: owner (account key, tag `pp-browser:group-dissolved-v1`); sent as a DM to each roster member. A receiver in the group, hearing it from the owner it knows, empties the roster, drops the send target, voids pending invites and marks the group `dissolved`; the chat stays, read-only, with one line. Repeats and copies for a group it is not in change nothing. The DM is kept out of direct chats; the group's chat gets the one notice.

Owner side, durable: one transaction writes the end (roster emptied, send target dropped, invites voided, `sync_state` `dissolved`, the signed dissolve held) together with a pending send per member (`group_dissolved`) and per outstanding invitee (`group_invite_refused`, reason `group_dissolved`) — `IGroupRosterStore::EndGroup`. They are sent through the outbox afterwards and removed once each copy is queued; the rest go again at start and after a failure (30 s, 2 min, 10 min; `GroupMembershipWorkflow::ResumePendingGroupSends`). A dissolved group answers a member check with the dissolve, so a restored member ends too; the owner's other devices are told on the control lane (`group_dissolved_sibling`) and, if off, find the locker's terminal tombstone at their next sync. Authority: the owner we know or its successor, not older than our roster, not handed on by then (A to B to A accepted). [WIRE § Group dissolved](../../modules/conversation/docs/WIRE.md#group-dissolved).

### State machine (per group, restored device)

```
restored (owner or not) --send group_roster_request--> checking   [receive: yes, send: no]
checking --valid owner-signed reply, removed=false--> active   [apply highest roster_epoch]
checking --valid reply, removed=true--> removed                    [read-only, "you were removed"]
any state --valid group_dissolved from the owner--> dissolved      [read-only, roster empty, no check, no reply; terminal]
any state --group message arrives while no check is running--> checking (again)  [its sender is online]
re-invited --> active   (member_joined snapshot is fresh; numbering continues, or the pair restarts)
```

The owner checks too (G013 amendment): a member may hold a newer statement the owner signed after the backup was written. A reply counts only if `request_id` matches an open request; completion does not go through `RequireNewerEpoch`. Unanswered checks stay `checking` and are retried (and restarted by any incoming group message); the app shows the state. History is not restored (a later feature, 1:1 and groups alike).

### Tests we will add with the implementation

- G010: restore, send in group; peers hold the message (lab: `restored_device_is_heard` for groups); re-invite after loss, same; epoch never reused.
- G011: restore, 1:1 then group and group then 1:1; both delivered, pair epoch never decreases.
- G012: roster_statement signature verifies; forged or older statement rejected; every roster event stores one.
- G013: stale backup (member removed after backup) leaves no send before sync; unchanged roster completes sync; removed=true gives read-only; owner reply beats a member's.
- G014: 51st invite refused; accept at full yields `group_invite_refused`; pending invites not counted.

Not proposed then: dissolve-for-everyone. Kenneth 2026-10-25: owner transfer (G009) stays; a hijacked owner account must not be able to erase a group. (G016 later chose dissolve.)

---

## Open groups (G017–G023)

Accepted 2026-11-05 and built in o1–o5 ([PHASES § O](PHASES.md#o--open-groups-g017g023)); the shipped wire is in [WIRE](../../modules/conversation/docs/WIRE.md). The product was unreleased: each step was a clean cutover.

### The owner's statement (G012, extended by G018)

The statement as built, with these fields added inside what the owner signs. **Built and wired** (o2: `modules/conversation/GroupRosterStatement.*`; the owner's device signs them through `group_roster_sync::OwnerDraft`). Normative wire: [WIRE § Owner-signed roster](../../modules/conversation/docs/WIRE.md#owner-signed-roster).

| Field | Meaning |
|---|---|
| `members[].role` | `owner` / `admin` / `member` |
| `members[].added_by` | who brought them (G019): the signer of the `add` the owner folded; empty for the group's first members |
| `preset` | `open` / `managed` (G017) |
| `title`, `title_version` | the group's name and its version (R4); as `group_renamed` today |
| `removed[]` | `{identity, removal, by}`: accounts removed and not re-admitted (G018 R2, G020); `removal` is the id of the `remove` change a re-admit names |
| `links[]` | live links: `{link_id, secret_hash, maker, expires_at, max_uses?, uses?}` (G021); `max_uses` omitted (0) means no limit; `uses` the joins by it the owner folded (o5) |
| `folded[]` | `{id, base_epoch}` of **every** change the owner has folded, in this statement and earlier ones (carried forward, so a device that missed a statement still drops what it folded) — but none whose `base_epoch` is below the floor; `base_epoch` as the change states it, at most the epoch of the statement that folded it |
| `change_floor_epoch` | a change made against an older statement (`base_epoch` below it) is dropped as too old, so `folded` need not name it. Folding at epoch e raises it to e − `kChangeFloorLag` (32), never lower; higher, up to e − 1, when `folded` would name more than `kMaxFolded` (512) |

JSON omits `added_by`, `title`/`title_version`, `removed`, `links`, `folded` and `change_floor_epoch` when empty or 0.

**Sign bytes (statement v4**, frozen in pp-specs' `group_roster_vectors.json`; JSON `statement_version: 4`, `ext_b64`, a typed `owner_public_key` and `owner_signature`) — the account key (ML-DSA-65) signs; after the header every string a u32 BE length then its bytes, every integer u64 BE, every list sorted (members and removed by identity, links by `link_id`, folded by id):

```
"pp-browser:group-roster-statement" 00 u8(4)   ("pp-browser:group-dissolved" 00 u8(4) for a dissolve, G016)
group_id, roster_epoch, owner,
member count, then per member: identity, role (as received), joined_at, added_by
preset (as received)
title, title_version
removed count, then per entry: identity, removal, by
link count, then per link: link_id, secret_hash, maker, expires_at, max_uses (0: none), uses
folded count, then per entry: id, base_epoch
change_floor_epoch
ext area   (u64 BE length of the entries, then the entries)
```

Verify also refuses a removed account that is also a member, a repeated removed account, link id or folded id, a folded entry below the floor, and a floor above the epoch. Nothing older verifies (the signed-format cutover is a clean break). An owner transfer is v2: `"pp-browser:group-owner-transfer" 00 u8(2)`, group_id, from, to, roster_epoch, ext area (JSON `transfer_version: 2`). Vectors: pp-specs `vectors/group_roster_vectors.json`.

**Why 32 (`kChangeFloorLag`).** Every statement is one act of the owner (an add, a removal, a role, a fold), so 32 statements is weeks of a busy group's life — far longer than a change spends in flight from a device that was offline — while `folded`, which rides every statement (every roster event and `member_joined`), names only the changes of the last 32 statements: about 80 bytes each, so a few kilobytes even for a group folding several changes a statement. A larger lag makes `folded` grow with it for no gain a user would notice; a smaller one turns a device offline over a few owner acts into lost changes.

### Change (G018)

`GroupChange` (`modules/conversation/GroupChange.*`; named apart from the store's `GroupRosterChange` notification):

```json
{
  "change_version": 2,
  "group_id": "group:…",
  "base_epoch": 7,
  "signer": "account:…",
  "signer_device": "<Peer ID of the signing device>",
  "signer_card": { "…": "the signer's account card, when the receiver may lack it" },
  "at": 1767225600000,
  "change": "add",
  "body": { "member": "account:…", "invite_nonce": "uuid" },
  "ext_b64": "<optional: the signed extension entries>",
  "signature": "<base64 typed ML-DSA-65 signature by the device key over the sign bytes below>"
}
```

- **Keys (G018 item 9):** a change is signed by the signing device's key, which must be on the signer's card (signed by the account key). The owner's statement stays signed by the account key. **Verify:** the card proves itself (`VerifyAccountCard`; its account id derives from its account key) and is the signer's, lists `signer_device`, and that device's signing key verifies the signature. `signer_card` is not signed: it proves itself.
- **Sign bytes (change v2):** after the header strings u32 BE length then bytes, integers u64 BE, id lists a u64 BE count then each id sorted; the extension area last. A `change` this build does not know is "update needed" (its body cannot be rebuilt):

```
"pp-browser:group-roster-change" 00 u8(2), group_id, base_epoch, signer, signer_device, at, change,
then the body by change:
  add          member, invite_nonce, link_id, readmits          (absent fields as empty strings)
  leave        adds (list), keeps (list)
  remove       member, adds (list), keeps (list)
  rename       title, title_version
  link_add     link_id, secret_hash, expires_at, max_uses (0: none)
  link_revoke  link_id
then the ext area
```

- **Change id:** lowercase hex of BLAKE2b-256(sign bytes). Two copies of one change (re-signed, or carrying a card) share it; a forged copy shares it too, so a copy whose signature fails is dropped, never held or folded, and a proved copy wins. `base_epoch` (the statement the signer held) and `at` are for display and diagnosis; validity is R1–R6 against the latest statement and the signers' newest cards.
- **`change` / `body`** (a field its kind does not carry must be absent):

| change | body |
|---|---|
| `add` | `member` (not the signer), exactly one of `invite_nonce` / `link_id`; a re-admit also `readmits` (the id of the removal it lifts) |
| `leave` | `adds` (the signer's adds it saw, R1 — the held ones and, since its own may have been folded by a statement a receiver lacks, the ids its statement's `folded` lists), `keeps` (the signer's own unfolded changes that count on the roster it holds, R3) |
| `remove` | `member` (not the signer), `adds` (the adds of that member it saw: held, and the ids its statement's `folded` lists, as for `leave`), `keeps` (the removed member's unfolded changes that count on the roster the remover holds; one not proved there yet, its signer's card missing, is not kept) |
| `rename` | `title` (1–256 bytes), `title_version` (> 0) |
| `link_add` | `link_id`, `secret_hash`, `expires_at`, `max_uses`? |
| `link_revoke` | `link_id` |

`adds` and `keeps` hold at most 256 distinct ids. Ids in `adds` that are not adds of the leaver (the removed member) change nothing; when there are more than fit, a producer keeps its held adds of that account first, then the folded ids of the newest folds.

- **Roster** (`ComputeRoster`, `modules/conversation/GroupRosterRules.*`): the latest statement, then every unfolded change by R1–R6. A function of the set: every step walks changes in change-id order, so no order between changes is needed. Changes for another group, already in `folded`, malformed or with a failing signature are dropped; a dissolved statement has no roster. How each rule reads:
  - **R6 / cards:** a change is checked against every card that proves itself for its signer — the one the device holds and any `signer_card` the changes carry; the newest (`issued_at`) is the signer's card. A device on none of them: void, held until a card arrives. A device on an older card but not the newest counts only if folded or kept; a device that keeps only an account's newest card proves such a change only when it carries the older card (`signer_card`), so a relayed change carries the card that lists its device.
  - **R3:** the signer's role is the latest statement's (`member` for anyone an add brought in); the signer must be in the group (left or removed: out) — unless a valid `remove` of the signer lists the change in `keeps` (counts then if that role allows it), or the signer's own valid `leave` lists it (counts as if the signer were still in, at the role it had; not for a signer someone removed — the remover decides).
  - **R1 / R2:** a remove of X takes X off the statement and undoes the adds of X it names; it voids every add of X signed by a *member* (named or not), while an owner's or admin's add it did not name stands. An add of an account on the statement's `removed` list counts only as an owner's or admin's re-admit whose `readmits` is that entry's `removal`; a `readmits` must otherwise name a valid remove of X. A leave takes its signer off the statement and undoes the adds of itself it names (an add it did not see stands). The owner cannot leave or be removed; an admin removes members only.
  - **R5:** the statement's members that stand, then the adds in change-id order, repeated until nothing more comes in: an add counts once its signer is in and takes a place while fewer than 50 are in.
  - **R4:** among valid renames above the statement's `title_version` and at most 1,000,000 above it (`GroupTitle`): the highest version, then the higher role, then the lower change id.
  - **R7:** the picture and each slot, each type alone ([WIRE § The group's picture and slots](../../modules/conversation/docs/WIRE.md#the-groups-picture-and-slots)): `JudgeEntries` over the held renames and those the statement folded or has its floor above. The one change that counts is kept past its fold (`GroupRosterView::KeptForAnEntry`), outside the changes hash and the `keeps` lists (`Settles`), until a statement carries the entry or it stops counting.
  - **Links:** a `link_add` (per preset) whose id is not taken; a `link_revoke` by the link's maker, an admin or the owner. A link is live while not revoked, not expired, and its maker is in the group.
- **Floor:** a change whose `base_epoch` is below the latest statement's `change_floor_epoch` is dropped (`TooOld`) before any rule runs.
- **Whose changes:** a change whose signer the group does not know (`GroupRosterView::known`) is dropped once the roster is computed; it does not count, so the roster is the same without it.
- **How many:** `GroupChangePlaces` counts the places over the whole set held (the decision's "How many"): each add held and each statement member paired with one ending that counts, the most pairs there can be, account by account. `HoldChanges` asks it for all that came at once, over one computed view; with 64 changes or fewer in all it need not. `TakesAMemberOut` is the cheap question a burst asks: whether a change takes someone out now, so that it does not queue.
- **Fold** (`FoldChanges`, owner side; the entries that count by a change go into the statement's extension area, every other entry of the one before is carried): the next statement (epoch + 1) holds the computed members (with `added_by`), removed, live links and title, and `folded` = the earlier `folded` plus every change the owner held except those that may still come to count (no card, a signer whose add has not arrived, a revoke of an unknown link). Void changes are folded too, so they stay void: a demoted admin's backdated removal must not count again if the owner later reappoints them.

### Wiring (o2, built)

- **Storage:** the held changes through `IGroupRosterStore` (`UpsertGroupChange`, `ListGroupChanges`, `StoredGroupChange`: the change's JSON, when it came, whether its line was shown), and each member's `added_by` on the roster. Changes are not in the account locker.
- **One apply path** (`group_roster_sync::ApplyView`): whenever the statement or the held changes change, the roster store becomes the held statement plus the held changes (`CheckChanges` against the kept cards and the carried ones, `ComputeRosterChecked`): members with role, joined_at and added_by (the contact ids kept), owner, epoch, preset, a newer title. Dropped changes go. It leaves the roster alone with no statement held or with one older than the roster's epoch (an owner event applied whose statement was not kept). Every path ends here: roster events (`KeepCarriedStatement`), `group_roster_statement`, settings, member check replies, a received change, a card that arrived.
- **Receive** (`group_change`, `InboundMembership::ApplyGroupChange`): from the signer or a member handing it on, to a member; kept when it proves itself or when no card lists its device (`NoCard`: the device is asked for its card; when a newer card is kept the groups holding that signer's changes are recomputed); forged: refused. A change that counts gets its line once (`line_shown`): a leave as `member_left`, a removal as `member_removed` with `by`, an add as `member_joined`. A recompute that takes us out marks the group `removed` (read-only, G020 3) and notices it like the owner's removal.
- **Producers:** `LeaveGroup` signs the leave (`DraftLeave`: `adds` the held adds of us plus our statement's `folded` ids, `keeps` our own held changes), holds it, fans it out, recomputes; the owner cannot. `RemoveMemberByIdentity`: the owner's removal stays `member_removed` + the re-signed statement, its own `remove` held first so the statement folds it (the `removed` entry names its id); an admin's is `RemoveAsAdmin` — `DraftRemove` (refused unless `GroupAllows(Remove, our role, preset, target role)`), held, sent to the remaining members first and then the removed account.
- **The picture's bytes** (`GroupAssets`, G024 9–11): set — sealed, put at the first relay of ours that offers it to anyone (the app's own first), then signed (`GroupMembershipWorkflow::SignPicture`); held as long as the relay allows, renewed half way, released once another counts, left to run out in 30 days once we are out of the group; fetched from `RelayAccess::StoreRelays` the entry names, one try per group in 10 minutes and 6 for a blob. The files and the holds are the app's to keep (`IGroupAssetStore`, `ProfileStores::group_assets`); without it groups show initials.
- **Owner fold:** every statement the owner signs is `OwnerDraft`: its roster rows (its own edits in), the removed the changes leave, the live links of makers still in, `FoldInto` (folded + floor), at one past the held epoch when it says something new. Triggered a few seconds (3 s) after a change reaches the owner's device (`ScheduleFold`), at messaging start (`FoldHeldChanges`), and before answering a member check; sent as `group_roster_statement`.

### Carrying the state and syncing

- **Each group copy's plaintext** (inside the AEAD, `group_copy_version` 2) carries `group_id`, the sender's `statement_epoch` and `changes_hash`: lowercase hex of BLAKE2b-256 over `"pp-browser:group-changes-v1"` (u32 BE length then bytes), the count (u64 BE), then each distinct id (u32 BE length then bytes) in sorted order — of the changes the device holds unfolded (`GroupRosterView::HeldIds`, `group_change::ChangesHash`; the store holds exactly those).
- **The relay sees no group (G018 item 7, built):** the envelope's `route` carries no `group_id` (sign v4), and the copy's relay stream id is `v1:g:` + hex(BLAKE2b-128(`pp-browser:group-stream-v1` ‖ group id ‖ lower account ‖ higher account)) + `:from:{sender_device}` — [§ Stream id](#stream-id).
- **A receiver behind the sender** — a lower statement epoch, or the same with another hash; not a sender behind us, which asks when our copy reaches it — sends `group_roster_request {group_id, request_id, roster_epoch, statement_epoch, changes_hash, after?}` (G013's control-lane request) to that sender, at most once per group every 30 s (`CatchUpLimiter`), with the group staying active (a catch-up does not stop sends; a G013 check in progress is not overridden). The reply carries the latest statement and, when the hashes differ, the changes the replier holds after `after` in id order — at most 64 and about 96 KB, each signer's card once (the asker stores it with each of that signer's changes), `more` when cut; the asker applies them through `ApplyView` and asks again after the last id. Without the asker's ids the replier cannot tell which ones it lacks: it sends what it holds, paged. G013's own check carries the same state, so a restored device gets the changes too.

### Invites (G019, built o4)

- **`group_invite`** as before, sent by whoever the preset lets invite, with `owner_identity` and `member_count` (additive): the group's name and member count, never the members.
- **`group_invite_accept`** goes to the inviter. The owner adds them itself (`member_joined` + its re-signed statement, `added_by` the owner). A member or admin checks its pending invite and that it may still invite (`ApplyInviteAcceptToRoster` → `SignAdd`), signs the `add` (`DraftAdd`: `readmits` for someone removed, owner / admin only), holds it, and only if it counts (R5) sends `group_change` with `newcomer` (card) to the members and the join bundle to the newcomer; else `group_invite_refused` (`group_full` / `not_allowed`).
- **The join bundle** is `member_joined` to the newcomer, from the owner or a member: `invite_nonce`, `added_by`, the members with their cards, `roster_statement`, `changes` (the add first, bounded, `more`). The newcomer checks the statement against the owner the invite named and that the roster it proves lists it (`CheckJoin`) before keeping anything (`ApplyJoinBundle`). Normative: [WIRE § Owner-signed roster](../../modules/conversation/docs/WIRE.md#owner-signed-roster).

### Invite link (G021, built o5)

```
pp://join/<base64url(link_id[16] || secret[16] || expires_at u64 BE ms || maker account id)>
```

- **Making** (`GroupInviteLinkWorkflow::MakeLink`): random id and secret (`group_invite_link::Mint`), a signed `link_add` (`DraftLinkAdd`: `GroupAllows(MakeInviteLink…)`, `secret_hash` = BLAKE2b-256 over `pp-browser:group-link-secret-v1`, the id, the secret) through `GroupMembershipWorkflow::CommitOwnChange`; the secret kept encrypted (`IGroupInviteLinkStore`). **Revoking:** `DraftLinkRevoke` (its maker, an admin, the owner).
- **The roster** (`ComputeRoster`): live links with their `uses` (the statement's plus the held adds carrying the id that took someone in); `ended_links` with why (revoked, maker out — also a `link_add` void only because its signer left —, expired). The fold signs `uses` into the statement's links.
- **Joining** (control lane, family `group join`, `modules/conversation/GroupLinkJoin*`): `group_join_request {request_id, link_id, secret}` → the maker's account; `JudgeJoin` (the secret first — no link here or no match: dropped, no reply —, then rate, revoked / maker out, expired, our standing, used up, removed, full) → `group_join_preview {request_id, group_id, owner, group_title, member_count, device}` or `group_join_refused {request_id, reason}`; the joiner's `group_join_confirm {request_id, device}` → `AdmitByLink` (the `add` with `link_id`, the members' `group_change`, the join bundle under the request id). The joiner's record (`JoinRecord`) is an accepted invite from the answerer, so `ApplyJoinBundle` takes the bundle as for an invite. Normative: [WIRE § Owner-signed roster](../../modules/conversation/docs/WIRE.md#owner-signed-roster).

### Removal (G020)

- **The `remove`** goes to the remaining members first. Built (o2) for admins; the owner's removal is `member_removed` with the statement re-signed (its `remove` folded at once).
- **The removed account** gets the change itself and goes to the G013 removed state, knowing who removed it. A newer owner statement that simply no longer lists us (the removal lost or not here yet) is the same state, naming no one; the removal arriving later finds us no member and adds nothing.
- **Bulk actions** are one `remove` per account (or one re-invite each), sent together (built o4: `RemovableAddedBy` — the members the person added whom our role may remove; `RemovedBy` — the accounts they removed still out).

### Make a group during a call (G022)

- **No new message.** The create-group path and `group_invite`, with `context: "call"` and the `call_id` (optional fields, written only on such an invite), so the invitee's device holds the invite among that call's (`GroupInviteGate::InvitesInSession`); invitees are named by account (people met in the call need not be contacts). Normative: [WIRE § Group made during a call](../../modules/conversation/docs/WIRE.md#group-made-during-a-call).
- **Consent (amendment, 2026-11-05).** Such an invite passes the invitee's `contacts_only` policy when the invitee is in that live call right now with the inviter (G022 Amended). The conversation asks through a port (`GroupInviteGate::InLiveSessionFn`) the product layer fills from the calls (`InLiveCallWith`, pp-cpp-realtime's `modules/calls/CallSessionQueries.h`); the conversation never names calls.

### Guests in a group's call

- See [calls V062](https://github.com/people-post/pp-cpp-realtime/blob/main/projects/p2p-av-calls/DECISIONS.md#v062--guests-in-a-groups-call-labelled-brought-by-members-removed-by-owner-and-admins).
