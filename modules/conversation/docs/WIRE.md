# conversation — wire formats

<!-- Moved here from the app's repo, 2026-12-12; earlier history is there. -->

The group chat's wire inside the ciphertext: what a group copy's plaintext holds, the membership controls, the
owner-signed roster and the changes on it, the roster check on the control lane, and the `text_spans` content type a
group's mentions ride. Normative: the codecs here and in delivery must match it. The decisions behind it are the
[group chat's](../../../projects/group-chat/DECISIONS.md) (G001–G023); the design, with the change's fields and
sign bytes, is its [DESIGN](../../../projects/group-chat/DESIGN.md).

The envelope around it (`RelayEnvelope`, its `route` and `copies[]`) and the relay's stream ids are the app's wire
contract: the relay reads them. The signed bytes are frozen in pp-specs' vectors (`vectors/group_roster_vectors.json`,
at the tag `cmake/PpPins.cmake` pins); released builds verify them, so they never change.

Encodings: **LenUtf8** / **LenBytes** are a u64 BE length then the bytes (`WireLenUtf8`, `WireLenBytes`: pp-cpp-common's `common/Serialize.hpp`); integers are
big-endian.

## Group copy plaintext

A group message goes as one record per member account, `route.kind` `group`, with a copy per member device (or the
member's account copy while we know none of its devices). Each copy is numbered in its pair (G010 / G011):
`session_epoch` is the device pair's `e2e_public` session epoch — the copy is keyed by that session — and `sender_seq`
the sender's own count for the group in that pair; receivers tell senders apart per (thread, sending device, epoch). No
envelope names a group (G018 item 7): a group copy's AEAD plaintext is a **group copy**, not a bare ChatPayload
(`GroupE2ePayloadCodec::EncodeCopyPlaintext` / `DecodeCopyPlaintext`, messaging) —

| Field | Encoding |
|-------|----------|
| `group_copy_version` | `u8` = **`2`** (G018 item 5; version 1, without the roster state, is not read: unreleased) |
| `group_id` | **LenUtf8** (1–128 bytes, no control characters) |
| `statement_epoch` | `u64` BE — the `roster_epoch` of the owner's statement the sender holds (0: none yet) |
| `changes_hash` | **LenUtf8** — lowercase hex BLAKE2b-256 of the unfolded changes the sender holds (`group_change::ChangesHash`: the tag `pp-browser:group-changes-v1` as a u32 BE length and bytes, the count u64 BE, then each distinct change id, sorted, as a u32 BE length and bytes); 64 characters |
| `chat_payload` | **LenBytes** — the message's ChatPayload v1 |

with nothing after it, the whole within `kMaxE2ePlaintextBytes`. A higher `group_copy_version` (read after the AEAD
opened) is "made by a newer app": the group the copy's stream id names (one the sender and we share; delivery's
`BuildGroupRelayStreamKey`) gets an "update to view" row, the sender's seq there consumed; with no such group, only the
notice. A receiver whose own roster is behind the copy's — a statement with a lower epoch, or the same one with another
`changes_hash` — asks the copy's sender for what it lacks (the catch-up below), at most once per group every 30 s; a
sender behind it is not asked (it asks when our copy reaches it). The AEAD and the signed copy hash bind the copy to the
group it names. The receiver refuses, before reading, a copy from a blocked sender or one it shares no group with;
after decrypting, one for a group that we and the sender are not both on its roster of (same outcomes as when the
route named the group). See [group chat DESIGN § Inbound ingest](../../../projects/group-chat/DESIGN.md#inbound-ingest).

## Membership controls

A membership event is a ChatPayload `system` message (`control_type` LenUtf8, `detail` LenUtf8 JSON). The group
membership `control_type` values: `group_invite`, `group_invite_accept`, `group_invite_decline`, `group_invite_refused`,
`member_joined`, `member_removed`, `group_change` (G018, below), `owner_transferred`, `group_renamed`, `group_forked`,
`group_dissolved` and `group_dissolved_sibling` (G016, below), `member_role_changed` and `group_preset_changed` (G017,
below), and the roster sync controls `group_roster_statement`, `group_roster_request`, `group_roster_reply` (below);
the codec is `GroupMembershipCodec`. Detail JSON schemas: [group chat DESIGN § Membership event wire schema](../../../projects/group-chat/DESIGN.md#membership-event-wire-schema).

## Owner-signed roster

Group chat G012, G013. `member_joined` and `member_removed` from the owner carry `roster_statement` in `detail`;
`owner_transferred` carries `owner_transfer`. Both are additive (an app before them ignores the field; a receiver
without them just holds no statement).

- `roster_statement` (roster statement v4; `GroupRosterStatement`): `{ statement_version: 4, group_id, roster_epoch, members[{ identity, role, joined_at, added_by? }], preset, title?, title_version?, removed[{ identity, removal, by }]?, links[{ link_id, secret_hash, maker, expires_at, max_uses?, uses? }]?, folded[{ id, base_epoch }]?, change_floor_epoch?, owner, owner_public_key, owner_chain[]?, ext_b64?, owner_signature }` (the optional fields omitted when empty or 0). `members` sorted by identity, exactly one `role: owner`, who is `owner`; any number `role: admin` (G017); the rest `member`; `added_by` who brought them in (G019: the signer of the `add` folded). `preset` is `open` or `managed` (G017: who brings people in and renames). `removed`: accounts removed and not re-admitted, `removal` the id of the `remove` that took them out (what a re-admit names, G018 R2). `links`: live invite links (G021, o5, below): `uses` how many joined by it in the changes the owner folded (0 omitted). `folded`: every change the owner folded into this statement or an earlier one whose `base_epoch` is not below `change_floor_epoch` — a device drops a change it names; a change whose own `base_epoch` is below the floor is dropped as too old. `statement_version` is read first (a higher one: "update needed", nothing verified; a lower or missing one: refused). `owner_signature` is the owner's **account** key's typed signature (`owner_public_key`, a typed key in base64; `AccountIdFromMlDsaPublicKey` of the raw key must equal `owner`) over the v4 bytes: `pp-browser:group-roster-statement` 00 u8 4, then `group_id`, `roster_epoch`, `owner`, the member count then per member `identity`, `role` (as received: a role this build does not know still verifies, then reads as `member`), `joined_at`, `added_by`; `preset` (as received; unknown reads as `open`); `title`, `title_version`; the removed count then per entry `identity`, `removal`, `by`; the link count then per link `link_id`, `secret_hash`, `maker`, `expires_at`, `max_uses` (0: none), `uses`; the folded count then per entry `id`, `base_epoch`; `change_floor_epoch` — every string a u32 BE length then its bytes, every integer u64 BE, every list sorted (members and removed by identity, links by `link_id`, folded by `id`), then the extension area (`ext_b64`'s entries; an unknown critical entry is "update needed" once the signature verifies). Verify also refuses a removed account that is a member, a repeated removed account, link id or folded id, a folded entry below the floor and a floor above the epoch. (Nothing older is read: the signed-format cutover is a clean break. Vectors: pp-specs `vectors/group_roster_vectors.json`.) A receiver takes the roles and the preset of the statement it keeps; its roster is that statement plus the changes it holds (below).
- **Changes on top of the statement (G018).** `group_change` (a stored DM, from the signer's device to each member, and for a `remove` to the removed account too — the members first, G020) `detail`: `{ group_id, change }`, `change` a signed roster change (v2; `GroupChange`): `{ change_version: 2, group_id, base_epoch, signer, signer_device, signer_card?, at, change, body, ext_b64?, signature }` — `change` one of `add`, `leave`, `remove`, `rename`, `link_add`, `link_revoke` with its `body` ([group chat DESIGN § Change](../../../projects/group-chat/DESIGN.md#change-g018): fields; sign bytes `pp-browser:group-roster-change` 00 u8 2, then its fields from `group_id` on as DESIGN lists them, then the extension area; the change id = hex BLAKE2b-256 of the sign bytes). `change_version` is read first; a `change` kind this build does not know is "update needed" (its body's layout is a newer app's, so its bytes cannot be rebuilt). `signature` is the typed signature of the **device** key of `signer_device`, which the signer's account card must list (G018 item 9); `signer_card` (not signed: it proves itself) rides the first send of a change. Every field is bounded, and a change past a bound is malformed ([group chat DECISIONS G018](../../../projects/group-chat/DECISIONS.md), the bounds on a change; `group_change::CheckShape`). A receiver in the group, from the signer or a member handing it on, keeps a change by someone the group knows (G018) that proves itself — or one no card it has lists the device of (it asks the device for its card, and the change counts once it arrives); a forged one is refused. Its roster is then recomputed: the latest statement plus every held change by R1–R6 ([DESIGN § Change](../../../projects/group-chat/DESIGN.md#change-g018)); a change that counts gets its line in the group's chat, once. Built producers (o2): **`leave`** — a member's leave is its signed change (it names the adds that brought the leaver in — those it holds and the ids its statement's `folded` lists, newest first within the 256 limit, so a receiver that missed that statement still undoes the add — and its own unfolded changes; an admin's `remove` names the member's adds the same way); `member_left` is no longer sent, and one received changes nothing. **`remove` by an admin** — admins remove members (not admins, not the owner); the removed account's chat goes read-only (`sync_state` `removed`). The owner's own removal stays `member_removed` with the statement re-signed at once (its own `remove`, signed and folded into that statement, is the `removal` the `removed` entry names). **`add` by a member or admin** (o4, G019, below) — the inviter's device signs it once the invitee accepts. **`rename` by a member or admin** (o4, G017) — whoever the preset lets rename (Open: any member; Managed: admins) signs `rename` with `title_version` one past the one that counts, at most 1,000,000 above the statement's (one further above does not count), and fans it out (the owner still sends `group_renamed`, or a statement when its version is out of that reach); the chat's shared title follows the rename that counts (R4). **`link_add` / `link_revoke`** (o5, G021, below) — a link's maker, per the preset, and its revoke by the maker, an admin or the owner.
- **Members invite (G019, o4).** Who may invite is `GroupAllows(Invite, role, preset)`: Open any member, Managed the owner and admins. The `group_invite` DM goes from the inviter as before, with `owner_identity` (the group's owner, omitted when the inviter is the owner) and `member_count` (how many are in the group; never who — the member list and cards reach only someone who joined), both additive; `actor_role` is the inviter's role. A member may not invite an account on the group's removed list (refused locally; such an add is void anyway, R2); the owner's or an admin's invite of one is a re-admit. The invitee's `group_invite_accept` goes back to the **inviter**, whose device checks its own pending invite (this group, this invitee, not expired, room left — else `group_invite_refused` `group_full`) and that it may still invite under the preset and its role now (else `group_invite_refused` with `reason: "not_allowed"`). The owner then adds them itself (`member_joined` with its re-signed statement, as before, now with `added_by`). A member or admin instead signs an **`add`** (`member`, `invite_nonce`, and `readmits` = the `removal` of the account's `removed` entry — the statement's, else the held removal that counts — when it brings back someone removed), holds it, recomputes, and — only if the add counts there (R5: else the invitee is refused `group_full` and the add goes nowhere) — sends `group_change` to every member but the newcomer with **`newcomer`** in `detail` (`{ member_identity, card? }`: the newcomer's account card as the inviter keeps it, kept by a member only once the add counts there; the relay reaches the newcomer by its Account ID, so no route rides along), then the newcomer's join bundle. The owner folds the add into its next statement (`added_by` the signer) when its device is online.
- **How long an invite is open.** The invitee's device holds a `group_invite` open until its `expires_at`, and no longer than a day and 5 minutes from when it took it, by its own clock (pp-specs programs/outside-time, rule 2b); an invite that states no end is open that long.
- **The join bundle (G018 item 6, G019 2):** what the inviter — the owner or a member — sends the newcomer is `member_joined` naming the newcomer, with `invite_nonce` (the invite it answers), `added_by`, `members[]` (with the cards the inviter keeps, as many as there is room for), `roster_statement` (the owner's: freshly signed by the owner, the one it holds from a member) and `changes[]` (every change the inviter holds, the add first, each signer's card once; at most 64, about 96 KB and what the statement leaves of a message; `more: true` when cut — the newcomer then asks the inviter, as a catch-up, for the rest). Each message is of a size that reaches every device of the newcomer (`delivery::MaxCopyPlaintextBytes`), filled in this order: the statement, the add, the other changes, the cards (the owner's first, the others' by account id). Cards with no room follow at once in further `member_joined` messages of the same form, at most 8 in all, each with the statement, the add (without the inviter's card: whoever reads its message has it), `invite_nonce` and in `members[]` those whose card it has, so that each proves the join by itself and a receiver may take them in any order or twice; who is listed never depends on a card. The newcomer takes it only from the inviter of an invite of its own it accepted (an owner that names none: the owner it knows) and trusts nothing in it: the statement must verify for the owner the invite named (or one its chain hands the group to), and the roster the statement and the changes give (each change proving itself) must list the newcomer — checked before anything is kept (`CheckJoin`), so a bundle that does not prove the join leaves the group as accepting left it. Only then is the statement kept, the changes held (no lines: they came before the join), the roster written, and the cards and routes kept for those it lists. The members' `member_joined` from the owner carries `added_by` too (G019 5).
- **Invite links (G021, o5).** A link is text, `pp://join/` + base64url (unpadded) of `link_id` (16 random bytes) ‖ `secret` (16 random bytes) ‖ `expires_at` (u64 BE, Unix ms) ‖ the maker's account id (UTF-8, the rest; at most 128 bytes, `account:…`) — nothing of the group, its name or its members (`GroupInviteLink`). Its maker (whoever the preset lets: `GroupAllows(MakeInviteLink…)`, Open any member, Managed the owner and admins) signs a **`link_add`** (`link_id` the 16 bytes as lowercase hex, `secret_hash`, `expires_at`, `max_uses`, 0 for no limit; lifetime 7 days, or less when its maker says so) and fans it out as `group_change`; `secret_hash` = lowercase hex BLAKE2b-256 over the tag `pp-browser:group-link-secret-v1`, the link id (hex) and the secret, each a u32 BE length then its bytes — the secret itself never enters the roster. A **`link_revoke`** (`link_id`) by its maker, an admin or the owner ends it. A member has at most 2 live links; a `link_add` past them does not count ([G021](../../../projects/group-chat/DECISIONS.md), how many links a member has). A link is live while not revoked, not expired and its maker is in the group (a maker who left or was removed takes their links with them, whatever the expiry; a `link_add` that no longer counts because its signer is out is such a link too). Its **uses** are the adds carrying its `link_id` that took someone in — the statement's `uses` plus the held ones; the owner's fold adds them in. The engine does not void an add over `max_uses`: the answerer refuses it (below).
  - **How long a link lasts.** The longest life of a link is 7 days (pp-specs programs/outside-time, rule 2b). A device holds the end a `link_add` states to no later than 7 days and 5 minutes after it first held that change, by its own clock; a later copy of the change does not move it. The owner writes the end held into the statement, for a link the statement before already listed no later than 7 days and 5 minutes after this fold. A link listed by an owner whose app does not do this yet may state a later end, and reads as live until it, or until 7 days after that owner's first fold that does. An end decides what is listed and who is let in, never which changes count.
- **Joining by a link (G021, o5)** rides the **control lane** under its own family (`group join`, `GroupLinkJoinFamily`: the joiner is a stranger, not a member; account copies carrying the sender's card, never stored, applied once within 10 min), `control_type` / `detail`:
  - `group_join_request` (joiner → the link's maker's account: every device of it may answer) `{ request_id, link_id, secret }` (`secret` lowercase hex).
  - `group_join_preview` (answerer → joiner) `{ request_id, group_id, owner, group_title, member_count, device }` — only once the answering device's checks pass: the group's shared name and how many are in it, never who; `group_id` and `owner` so the joiner can take the join bundle (its statement must verify for `owner`, as an invite's `owner_identity`); `device`, the answering device's PeerId (the confirm names it, so one device admits).
  - `group_join_refused` (answerer → joiner) `{ request_id, reason }`, `reason` one of `expired`, `revoked` (revoked, or its maker out), `used_up`, `removed` (the joiner is on the removed list: only an owner's or admin's invite brings them back, G020 5), `group_full`, `rate`. A word the joiner does not know reads as `revoked`.
  - **No reply for an unknown link or a wrong secret.** A request whose link no group on the answering device names (and that it did not make), or whose secret does not match, is **dropped**: nothing is sent, so a stranger can neither make our devices write to any account nor use the reply to learn whether a link exists. Dropped requests are counted together and logged at most once a minute with their number — never the requester or the link id. Every refusal above is sent only after the secret matched. The joiner hears nothing within 15 s.
  - `group_join_confirm` (joiner → the answerer's account) `{ request_id, device }` — only the device named acts, and only for a request it previewed to that account within 10 min.
  - **The answerer's checks** (`group_link_join::JudgeJoin`), in order: the secret — against the `secret_hash` of a group's roster here that names the link (live or ended), else against the secret of a link this device made (`IGroupInviteLinkStore`, while the profile is unlocked), in constant time — no link or no match: dropped (above); at most **20 requests an hour per link** (in memory, counted only once the secret matched) — else `rate`; revoked or its maker out — `revoked`; expired — `expired`; a link of its own the roster no longer names (its revoke or the maker's leave folded away, the group gone) — `expired` past its expiry, else `revoked`; the answerer in the group and still allowed to add under the preset — else `revoked`; `uses` < `max_uses` — else `used_up`; not on the removed list — else `removed`; room under 50 (someone already in is let through: they get the bundle again) — else `group_full`. On the confirm it checks again (no new rate count), then signs an **`add` with `link_id`** (never a re-admit), holds it, and — if it counts (R5) — sends `group_change` with `newcomer` to the members and the join bundle (`member_joined`, above) to the joiner with `invite_nonce` = the `request_id`; else `group_join_refused` (`group_full`).
  - **The joiner** accepts a preview only from the link's maker's account, for a request of its own; on Join it keeps the join's record — an accepted invite from the answerer under the request id, naming the preview's owner (`group_link_join::JoinRecord`) — makes the group's chat, and sends the confirm. The join bundle is then taken from the answerer of a join it confirmed, for that request alone, and checked like any bundle (`CheckJoin`: the statement for the owner, the roster listing the joiner). The joiner's own `group_invite_policy` does not apply: they asked to join. A link already past its expiry is refused on the joiner's device without asking.
  - The add's line is `member_joined` with **`by_link: true`** (additive) and `added_by` the answerer.
  - **Stated limits:** whoever holds a link learns its maker's account; a leaked link lets strangers ask, and join, until it expires, is used up or is revoked (admins remove, G020). The request goes to the maker only — the link names nobody else — so a link works while one of its maker's devices is online to answer; the answerer's rate limit and its open previews (at most 256) are per device and in memory. A flood of made-up requests costs the answering device its search for the link and the secret's check, nothing it sends. Two of the maker's devices answering the same request each preview it; only the one the confirm names admits.
- **The owner folds** the changes it holds into its next statement — every statement it signs folds them (`roster_epoch` one past the one held when what it says changed): a few seconds after a change reaches its device, and when its messaging starts — and sends it as `group_roster_statement`. Folding at epoch e raises `change_floor_epoch` to e − 32 (never lower) and leaves out of `folded` what is below it.
- `member_removed` `detail` carries `by` (who removed them: the owner here) since G020.
- `owner_transfer` / each `owner_chain[]` entry (owner transfer v2): `{ transfer_version: 2, from, from_public_key, to, roster_epoch, ext_b64?, signature }`, `from_public_key` and `signature` typed, signed by `from`'s account key over `pp-browser:group-owner-transfer` 00 u8 2, `group_id`, `from`, `to`, `roster_epoch` (same encoding), then the extension area. `transfer_version` is read first. A statement's chain lists every transfer since the group began, oldest first, each starting where the last ended, epochs rising to at most the statement's, the last ending at `owner`. A device that knows owner X accepts a statement signed by its owner when that owner is X or the chain moves the group away from X, by a transfer later than the one that made X the owner (of X's statement held, the last of its chain; when the statement held is still the owner's before X, one later than that statement); among valid statements one signed by an owner a chain shows had already handed the group on at that epoch loses, then the highest `roster_epoch` wins. A statement of another owner's so accepted is the roster from then on, at its own epoch, also when the owner before had said a higher one.
- `group_roster_statement` (owner → members) `detail`: `{ group_id, roster_statement }` — sent when no roster event carries the new roster (after a fold, and by a new owner once a transfer reaches it).
- `member_role_changed` (owner → members, a stored DM) `detail`: `{ group_id, member_identity, role, roster_epoch, roster_statement }` with `role` `admin` or `member` (never `owner`: that is a transfer); `group_preset_changed` the same with `preset` instead of `member_identity` / `role`. Each bumps the roster epoch. A receiver in the group applies the carried `roster_statement` only when its sender is that statement's owner, refuses the event when the statement does not bear it out (the member holds that role, the preset is that one), and keeps the group chat's line. Who may do what under a role and preset is `GroupAllows` (`modules/conversation/GroupPermissions.h`); `@everyone` reaches from the owner and admins.
- `group_roster_request` (a member checking its roster, e.g. after a restore → the owner and the members it knows) `detail`: `{ group_id, request_id, roster_epoch, statement_epoch, changes_hash?, after? }` — `statement_epoch` and `changes_hash` what the asker holds (as its group copies carry them). A check still unanswered is asked again (a new `request_id`) after 15 s, 60 s and 5 min, as well as when a member's group message arrives or messaging starts: an answer can be lost, sealed for a device the member did not know yet, on a lane that does not resend. **Catch-up (G018 item 5):** the same request, to the one member whose group copy showed a newer roster, while the group stays active (sends go on); `after` asks for the changes after that id when a reply had more.
- `group_roster_reply` (→ the asker) `detail`: `{ group_id, request_id, roster_statement?, removed, changes[]?, more? }`. The owner answers with a statement signed now (folding first what it holds); a member with the one it holds, and `removed: true` when its roster no longer has the asker (not while it is checking its own). When the asker's `changes_hash` is not the replier's, `changes` carries the unfolded changes the replier holds (after `after`, in id order; each signer's card once), at most 64, about 96 KB and what the statement leaves of a message, but at least one when the asker has that statement already — `more: true` when there are more, and the asker asks again `after` the last one. The asker keeps those that prove themselves and recomputes its roster.

## The group's picture and slots

What a group has beside its roster is said by entries of the signed extension area (`ext_b64`), in the owner's statement and on a `rename` change ([G024 and G025](../../../projects/group-chat/DECISIONS.md); types in pp-specs [EXTENSION_TYPES](https://github.com/people-post/pp-specs/blob/main/contracts/EXTENSION_TYPES.md), cases in its `vectors/group_roster_vectors.json`: `picture_*`, `slot_*`). None is critical: an app from before them takes the change or statement as it would without it. Integers are big-endian; a value is read exactly.

| Type | Entry | Value |
|---|---|---|
| `0x0008` | `group_picture` (`GroupPicture`) | `u64` version ‖ `u8` has picture (0, 1) ‖ with 1: `u8` image type (1 JPEG, 2 PNG, 3 WebP) ‖ 33 bytes blob id ‖ `u64` sealed length (at most 131072) ‖ 32 bytes key ‖ 24 bytes nonce ‖ `u8` n (at most 4) ‖ n × 32 bytes relay id. With 0 the picture was taken away |
| `0x0200`–`0x020b` | `group_slot` (`GroupEntries`) | `u64` version ‖ the bytes of the slot's use; 8 to 240 bytes in all. No use is given out yet: every app counts, keeps and folds them all |

- **A value that is not so says nothing**, and never refuses the object that carries it. A slot's bytes after its version never decide what counts.
- **Which one counts (R7)**, for each type on its own: among the statement's and those of the renames that count by R3, the highest version (at most 1000000 above the statement's), then the higher role, then the lower change id. Who may change it: the picture and `0x0200`–`0x0207` whoever may rename; `0x0208`–`0x020b` the owner and admins.
- **The change** repeats the statement's title and `title_version`, so R4 passes over it; in a group never renamed, the title the device shows at version 1.
- **The picture's file** is sealed with XChaCha20-Poly1305 under the entry's key and nonce, no associated data, and is the blob the id names: at a relay's store, held for anyone to read (pp-specs STORE.md). A reader asks only a relay the entry names that it uses anyway or that its app comes with, without naming its account.
- `group_picture_changed` is a device's own chat line, detail `{ group_id, taken_away }`. It is never sent, and refused from the wire.

## Group changes lost

`group_changes_lost` is a device's own chat line too, never sent and refused from the wire: changes made on this device that an owner-signed statement settled (named in `folded`, or below the change floor) and that the group does not show once the statement is taken in (`ChangesLost`). Detail `{ group_id, lost: [{ kind, member?, by_link?, title?, link_id? }] }`, in the order this device first held them, one line for each statement that settles any.

- `kind` is `add` or `remove` (with `member`, the account; `by_link` for one who came by a link), `rename` (with `title`), `link_add` or `link_revoke` (with `link_id`). A reader passes a kind it does not know on as such.
- Only the device that made a change says so, once: a change that a member hands back later is settled already. A leave is not among them, nor a change that carries an entry of the extension area.

## Group dissolved

G016. `group_dissolved` (owner → each member, a stored DM) `detail`: `{ group_id, roster_statement }` where
`roster_statement` is the form above with `"dissolved": true` (omitted otherwise) and `roster_epoch` one past the
owner's last. A dissolved statement (`statement_version: 4` too) is signed under its own domain
`pp-browser:group-dissolved` in place of `pp-browser:group-roster-statement` (everything else as above), so a roster
statement cannot be turned into one nor the reverse; it is never held as a roster (`KeepStatement` refuses it). A
receiver acts only when it is in the group, the sender is the statement's owner, and the statement verifies for the
owner it knows (or one the chain hands the group to): it empties the roster, drops the send target, voids pending
invites to the group and marks it dissolved (`group_metadata.sync_state` `dissolved`); the chat stays, read-only, with
one line. The owner must also be the one we know or one the chain hands the group to (as for a roster statement), the
statement not older than our roster epoch when it is the one we know, and its owner not handed on by then — judged against the transfers we hold and the statement's own (a
former owner and a stale chain are rejected; A to B to A is accepted again). Not in the group, already dissolved, or not
holding the group: ignored.

A dissolved group **answers a `group_roster_request` with the dissolve** in `group_roster_reply.roster_statement` (the
owner signs it again), and a requester that gets one applies it by the same rule, so a restored member leaves
"checking" and keeps the chat. The owner's **other devices** are told on the control lane (`group_dissolved_sibling`,
same `detail`, from our own account only) and end the group the same way. An invitee whose invite is still out gets
`group_invite_refused` with `reason: "group_dissolved"` (also for an accept that arrives later); one that had already
accepted ends its group, and the invite's card closes. The DM carrying it is kept out of direct-chat transcripts,
previews, unread counts and notices (the group's chat gets the one notice). An app before G016 does not know the type:
it stores a plain system line in its direct chat with the owner (the DM's `display` text) and the group goes on for
it — its sends are dropped by every app that dissolved.

## Group made during a call

G022. `group_invite` `detail` may carry `context: "call"` and `call_id` (additive: omitted on any other invite; an app
before them shows the ordinary invite). The inviter sets them when it made the group from that call; the invitee is
named by account, since people met in a call need not be contacts. The invitee's `group_invite_policy` (`everyone` by
default since 2026-11-11; this describes a profile set to `contacts_only`) refuses a stranger's invite — except one
with `context: "call"` whose `call_id` is a call this device is in right now with the inviter in it too (both Joined,
the call not ended; `GroupInviteGate::InLiveSessionFn`); a blocked inviter, and the `nobody` policy, still refuse it.
Such an invite is still the ordinary one: nobody is added without accepting it. While the call goes on the invitee's
device holds it among the call's invites (`GroupInviteGate::InvitesInSession`): accepting is the ordinary
`group_invite_accept`; leaving it leaves it pending. The live call is not tied to the group. The group's first line
(local to each side: the maker's `member_joined` for itself, the joiner's on accept) carries `context: "call"`.

## Group size

G014: at most 50 active members (pending invites do not count; `kMaxGroupMembers`). The owner — and since G019 any
inviter — refuses to create or invite past it; an accept that comes when the group is full adds no one, and the inviter
sends the invitee `group_invite_refused` (a DM) `detail`: `{ group_id, invite_nonce, reason: "group_full" }`
(`"group_dissolved"` after G016, above; `"not_allowed"` after G019: the inviter may no longer add them). The invitee,
for an invite of its own from that sender, drops the group it made on accept (removed: read-only, with a line saying
why).

## Roster sync on the control lane

`group_roster_request` and `group_roster_reply` ride the **control lane** (`route.kind` `control`: an account copy with
the sender's `sender_card`, never stored, applied once while fresh; `GroupRosterSyncFamily`): the asker may be a device
restored from its backup, which keeps none of the account cards it had, and a device copy carries no card. One that
arrives in the chat stream is dropped. `group_roster_statement` is a stored DM, kept out of transcripts, previews and
unread counts.

## text_spans

ChatPayload `content_type` **`6`**: text with marked ranges — today a group message's mentions (group chat
[G015](../../../projects/group-chat/DECISIONS.md#g015--mentions-in-group-messages)). The codec is delivery's
(`modules/delivery/TextSpans.h`, `text_spans::`, with `ChatPayloadCodec`). A message with no span is still sent as
`text` (`0`). Integers are big-endian; **LenUtf8** / **LenBytes** as above:

| Field | Encoding | Notes |
|-------|----------|-------|
| `sub_version` | `u8` = **`1`** | |
| `count` | `u8` | spans, at most **64** |
| span × `count` | `kind` `u8`, `start` `u32`, `end` `u32`, `body` **LenBytes** | `[start, end)` is a **UTF-8 byte** range of `text`; `body` is the kind's own fields |

Full layout: `payload_version(1) | 6 | LenUtf8 text | sub_version(1) | u8 count | count × { u8 kind, u32 start, u32 end, LenBytes body }`.

| `kind` | Name | `body` | Range covers |
|--------|------|--------|--------------|
| `1` | mention | `account_id` **LenUtf8**, nothing after | `@` + the member's public nickname as the sender's app inserted it |
| `2` | everyone | empty (length 0) | the inserted `@everyone` text, in the sender's UI language — display only, the kind carries the meaning |

A kind the receiver does not know is kept (its body as received) and not acted on: the text shows as normal. New kinds
(a link, a reply quote, formatting) need no new content type and no "update to view" on older builds.

**Receive checks, two levels:**

1. **Structure** (reject the whole message, like any known type): a length past the end, bytes left after the last span (`ExactEnd`), a `sub_version` other than `1` (a higher one is a newer app's: "update to view"), `count` above 64, more than **50** mention spans (the group size limit, G014), two mention spans for one `account_id`, more than one everyone span, a known kind whose body is not exactly its fields.
2. **Ranges** (drop only the offending span; the text is shown as normal and one log line is written without account id or text): a range outside `text`, `start >= end`, overlapping another span, an end not on a UTF-8 character boundary, or a mention / everyone range whose text does not start with `@`.

**Eligibility is not checked at decode.** Spans that pass both levels are stored as they came. Mentions count only in a
**group** thread (in a direct chat the text shows plain). Whether `account_id` is a member, and whether an everyone
span came from the group's **owner** or an **admin** (G017: the owner the signed roster names, G012 — a former owner
whose handover we hold cannot use it — and the admins that roster lists), is checked against the local roster when the
message is **displayed** and when the **notification** is decided (`MentionVerdictFor`, messaging's `MentionAlert`);
one that fails counts as not there. Notifying: G015.

**Local form:** a decoded `text_spans` is stored as `ChatContentType::Text`; `payload_json` is
`{ "text", "spans": [{ "k", "s", "e", "id"?, "body"? }] }` — `id` for a mention, `body` (base64) for a kind this build
does not know. Re-encoding a stored message for the same chat (history answer, resend) writes the spans back as
received, unknown kinds included (`6` when any, else `0`). A copy into another chat (a future forward or quote) drops
mention and everyone spans: those members are not that chat's.

Example (logical): `text = "Hi @Li Wei, all set"`, one mention of `acc-li` over `@Li Wei` (bytes 3–10) →
`01 06 | LenUtf8 text | 01 | 01 | 01, 00000003, 0000000a, LenBytes(LenUtf8 "acc-li")`. An app before `text_spans` shows
an "update to view" placeholder; all devices of a group are expected on one build (unreleased, no backward
compatibility).
