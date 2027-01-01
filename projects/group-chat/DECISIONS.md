# Group chat — decisions log

<!-- Moved here from the app's repo, 2026-12-12; earlier history is there. -->

Prefix **G**. The engine's decisions: membership, the owner's statement and the changes on it, their wire, the checks
and the limits. What the user sees of a group (screens, copy, flows) is the app's: G007, G009, G015, G017 and
G019–G022 keep their engine items here and say in one line which moved to the app, under the same id. Wire:
[WIRE.md](../../modules/conversation/docs/WIRE.md). Cross-project refs (the app's repo): chat-storage D076 / D089 /
D095, e2e E022.

---

## G001 — Invite authority: owner-only (v1), role-extensible schema

**Date:** 2026-07-16  
**Status:** Amended by [G017](#g017--open-groups-roles-and-two-presets) / [G019](#g019--members-invite-the-invitee-consents-who-brought-whom-is-shown) (accepted 2026-11-05; built with o1 / o4): admins exist, and any member may invite in an Open group  
**Decision:** v1 enforces **owner-only** invite, remove, rename, and ownership transfer. Wire and storage include `MemberRole` (`owner` | `admin` | `member`), `PermissionFlags`, and `group_policy.invite_policy` (`owner_only` | `admins` | `any_member`) so v1.1 can enable admins or any-member invites without a wire bump.  
**Rationale:** Simple spam surface for v1; avoid second migration when roles expand.  
**Alternatives:** Any-member invites in v1 (rejected — spam); hard-coded owner-only without role fields (rejected — blocks v1.1).

---

## G002 — Fork history: fresh start (v1), copy-ready wire

**Date:** 2026-07-16  
**Decision:** v1 forks always create a new `group_id` with an **empty transcript**. `group_forked` events carry `history_mode` (`fresh` | `copy_to_fork_point` | `user_selected`), optional `source_group_id`, and optional `fork_message_id` for future copy. `IThreadStore::ExportMessagesUpTo` is the v1.1 hook.  
**Rationale:** Lowest complexity for first ship; same event type supports copy later.  
**Alternatives:** Copy history in v1 (deferred); fork without audit event (rejected).

---

## G003 — New member history: full backfill on join

**Date:** 2026-07-16  
**Status:** Amended by [G023](#g023--privacy-in-open-groups-history-from-the-join-the-relays-view-comes-later) (accepted 2026-11-05): a newcomer sees messages from the join; the full backfill below was never built, and a full-history option waits for backfill  
**Decision:** Accepted members receive **full group history** via peer backfill. `history_visibility` on group metadata defaults to `full`; `since_join` reserved for private-group mode.  
**Rationale:** Matches common chat UX.  
**Alternatives:** Join-point-only history in v1 (deferred via metadata field).

---

## G004 — Group identity: locally generated `group:<uuid>`

**Date:** 2026-07-16  
**Decision:** Creator generates UUID locally; wire format `group:<uuid>`. First creator is initial owner. No relay-assigned group ids.  
**Rationale:** P2P-first; no relay dependency for identity.  
**Alternatives:** Relay-assigned ids (rejected).

---

## G005 — Offline invites: outbox queue

**Date:** 2026-07-16  
**Decision:** Invites to offline peers reuse the existing **outbox** pattern with retry until delivered or expired.  
**Rationale:** Consistent with direct messaging delivery.  
**Alternatives:** Drop invite if peer offline (rejected).

---

## G006 — Membership authority vs message sync

**Date:** 2026-07-16  
**Status:** Amended by [G018](#g018--members-and-admins-sign-roster-changes-on-top-of-the-owners-statement) / [G019](#g019--members-invite-the-invitee-consents-who-brought-whom-is-shown) (accepted 2026-11-05; G018's changes built, a member's `add` built with o4): the member who sent the invite commits the add as a signed op; the owner is no longer the only one  
**Decision:** **Owner-signed roster events** are authoritative for membership. **Per-sender `sender_seq`** + relaxed ingest (D046) handles message divergence — not owner arbitration. `session_epoch` bumps on membership/crypto changes.  
**Rationale:** Aligns with D089 tier design; avoids single-writer bottleneck for messages.  
**Alternatives:** Owner as message sync authority (rejected).

**Invite commit (clarification):** A pending invite is not membership. `group_invite_accept` is a request the owner validates against the pending row; the peer-facing commit is owner-signed `member_joined` (monotonic `roster_epoch`). Group encrypt targets are active roster members only.

---

## G007 — Invite spam controls (three layers)

**Date:** 2026-07-16  
**Decision:** (2) `TrustLevel::Blocked` enforcement at ingest; (3) profile setting `group_invite_policy`: `everyone` | `contacts_only` | `nobody` plus rate limits on pending invites. Both are `GroupInviteGate`'s (`modules/conversation/GroupInviteGate.h`: the inviter's standing, the policy, `kMaxPendingInvitesPerDay`).  
**Rationale:** Layered defense without blocking all DMs from a contact.  
**Alternatives:** Contact block only (insufficient for group spam).

Item (1) (per-invite Decline / Block inviter: what the user sees) moved to the app, with this id.

---

## G008 — Group wire: N ciphertexts per member (D095)

**Date:** 2026-07-16  
**Decision:** Group outbound uses `body.e2e.member_payloads`: map of recipient communicating identity → base64 AEAD blob. Pairwise secrets reuse `ChatTargetKey` machinery (E022).  
**Rationale:** Resolved O008/D095; reuses 1:1 crypto.  
**Alternatives:** Single group PSK (rejected — E022); MLS v1 (deferred).

---

## G009 — Owner leave uses transfer+leave; prune is owner-choice

**Date:** 2026-07-24  
**Status:** (2) amended by [G020](#g020--removing-a-member-order-notice-re-admit) (accepted 2026-11-05, not built): admins may remove members too  
**Decision:** (1) Owner leave of a multi-member group fans out a single `owner_transferred` DM with `leave_previous: true` so peers apply succession and remove the old owner atomically. Plain `member_left` from a recorded owner is rejected. Solo-owner close is local dismiss only. (2) Send/encrypt failure marks a member unreachable locally; only the owner may `member_removed` after explicit confirm — no auto-drop.  
**Rationale:** Avoids transfer-without-leave / leave-without-transfer split-brain; keeps prune under human control; Fork is the ownership escape hatch.  
**Alternatives:** Separate transfer then leave DMs; auto-promote next member; auto-prune on N failures.

Item (3) (the unreachable owner's in-chat advisory: what the user sees) moved to the app, with this id.

---

## G010 — A sender that restarts in a group starts a never-used epoch

**Date:** 2026-10-25  
**Status:** Accepted (Hongwei, 2026-10-25) — **superseded in mechanism by the per-pair numbering amendment below** (the goal stands: a restarted sender is never taken for one already held)  
**Decision:** `group_targets` gets `restart_pending` (additive column, same pattern as the `chat_targets` column of 3cf0a14c8). Set on restore from the local account backup, and on accepting a **rejoin invite**: the invitee cannot tell from local state that it was a member before (it lost the group), but the owner can, so a `group_invite` to an identity already on the owner's roster carries `rejoin: true` and that member's `sender_epoch_floor`. The next group send uses epoch = max(`sender_epoch_floor` from the owner's statement or rejoin invite (G012), the highest `seen_epoch_from_you` in roster replies (G013), the backup's epoch, the locally persisted max) + 1, seq 1, and clears the flag. No wall clock. Receivers need no change: `chat_target_epoch` of a group envelope is the envelope's own epoch (`RelayReceivePipeline.cpp:1185`), so a never-used epoch starts a fresh sync state and is accepted.  
**Rationale:** Today AcceptInvite seeds `group_targets` with (1, 1) (`GroupMembershipWorkflow.cpp:342`, upsert, so an existing row is overwritten too), and a restored device has no seq. It numbers from 1 in its old epoch, and peers drop those messages as "another message holds this seq (a sender rewound within the epoch)" (`E2eIngestClassifier.cpp`, SilentDiscard, relaxed branch). Same mechanism as the 1:1 bug fixed in 3cf0a14c8, which covers Direct threads only. A wall-clock epoch would let clock skew push the epoch into the future for good, and would show members when the device was restored.  
**Alternatives:** Receiver accepts an envelope flagged "sender restart" as a new sequence (the sender need not know any old epoch; costs a signed envelope flag and receiver state reset, and a replayed flagged envelope must not reset anything).
**Accepted amendment (Hongwei, 2026-10-25):** the floor arrives with the member check (G013): the owner's `sender_epoch_floor` in the statement and each replier's `seen_epoch_from_you`, so a restored device learns it before its first send at no extra round trip. The receiver-side "sender restart" flag is rejected: a replayed flagged envelope would have to be told apart from a real restart.
**Superseding amendment — numbering per pair (Hongwei, 2026-10-25):** a member only ever receives its own copy of a group message, so a copy is numbered in the pair: `session_epoch` is the pair's e2e_public session epoch and `sender_seq` the sender's own count for this group in that pair (`group_member_seq`, kept across leave and re-join). The key is the pair's session at that epoch. A device that lost its counts is the pair's restart (D014, 3cf0a14c8): the first send to that member, 1:1 or group copy, moves the pair to its next epoch from seq 1. No group epoch, no floors, no `rejoin` flag, no own epoch in the backup; a member removal bumps nothing. Old and new apps keep reading each other's group copies (the envelope epoch is the pair's, which is what old receivers look the key up by). Supersedes the floors above and the `key_epoch` / sign v3 of the G011 amendment (built, then withdrawn on this branch before merge). Two linked devices of one account: the pair becomes a device pair (the app's multi-device project, M021) — one copy per member device, numbered in that device pair.

---

## G011 — Group epoch decoupled from the pair session epoch

**Date:** 2026-10-25  
**Status:** Accepted (Hongwei, 2026-10-25) — **implemented** with numbering per pair (see the G010 amendment); the `key_epoch` mechanism below was withdrawn  
**Decision:** Group sends use the pair's current PSK session. The group epoch in the envelope is used only for receiver de-dup and ordering, not to select or create a pair session. Suspected, not yet proven: first pin it with a test (restore, then send 1:1 then group, and the reverse; assert both delivered and the pair epoch never decreases).  
**Rationale:** `GroupE2ePayloadCodec.cpp:39` resolves the pairwise master PSK with `ResolveMasterPskForEpoch(target_key, group_epoch)`, which matches only the current or retired epochs. On a miss it opens a new key_init session and saves it with `record.session_epoch = group epoch` (`:67`). After a restore, where the group epoch (G010: higher or lower than the pair's) differs from the pair's epoch (bumped by 3cf0a14c8), this could write a lower epoch into the pair record and rewind the 1:1 chat.  
**Alternatives:** Keep one shared epoch and make the group bump also bump the pair (couples two sequences, more key_init churn); give groups their own PSK table keyed by (peer, group_id).
**Accepted amendment (Hongwei, 2026-10-25):** confirmed in code — on a miss `EncryptForMembers` saves a new session into the pair's `chat_targets` row with `session_epoch = group epoch`, overwriting the 1:1 session, and the 1:1 restart of 3cf0a14c8 makes the two epochs differ more often. The group's message numbering keeps its own epoch; a group send uses the pair's current session (opening one at the pair's own epoch when there is none) and never writes the group epoch into the pair row.
**How, first built (withdrawn — see the G010 per-pair amendment):** the group envelope names the pair's session epoch in a signed `key_epoch` (sign v3; MESSAGE_ENCRYPTION § Canonical relay-envelope signing bytes). Each member's copy is exactly a pairwise `e2e_public` message at that epoch, opened and announced as a 1:1 send does; the receiver reads and keeps it as one (`ReconcileE2ePublicSession`). Chosen over trial decryption (no wire change, but the receiver could not tell which pair epoch a group-carried opener belonged to). Clean cutover: group messages between old and new apps are refused. Also found and fixed by it: after any member removal (which moves the group epoch) the owner's second message and every other member's failed ("Missing key_init_b64"); lab `group_after_member_removed`.

---

## G012 — Owner-signed roster statement; any online member can relay it

**Date:** 2026-10-25  
**Status:** Accepted (Hongwei, 2026-10-25), amended: the statement carries the member list only (no `sender_epoch_floor` — numbering is per pair, G010) — **extended by [G018](#g018--members-and-admins-sign-roster-changes-on-top-of-the-owners-statement)** (built 2026-11-05): the statement stays the base; members and admins sign changes on top. Amendment (3) below (the owner re-signs after a `member_left`) is **superseded by G018**: a leave is the leaver's signed change and the owner folds it  
**Decision:** On every roster change the owner signs a full `roster_statement` (members with role and joined_at, `sender_epoch_floor` per member, `roster_epoch`, owner signature) and sends it with the roster event. Every member stores the latest one. Wire in DESIGN.md "Restore and roster sync".  
**Rationale:** Today only `member_joined` can carry a roster (optional `members`, a snapshot for the newcomer); `member_left`, `member_removed`, `owner_transferred`, `group_renamed` carry only the changed identity and `roster_epoch`. A restored device therefore cannot learn the current roster from any single event, and nobody can prove what the roster is except the owner. The signed statement is verifiable offline from any member, and its epoch floors feed G010.  
**Alternatives:** Owner-only answers (a restored member waits for the owner to be online); replay the event log (long, needs history); unsigned rosters from members (a member could forge adds or removals).
**Accepted amendments (Hongwei, 2026-10-29) — implemented:** (1) **Account key, self-certifying.** The owner signs with its account ML-DSA key and the statement carries that key: its account id is derived from it, so any member can hand the statement on and the receiver checks it offline. (2) **Owner chain.** A transfer is signed by the owner giving the group up (`owner_transfer` in `owner_transferred`); statements carry every transfer since the group began, so a device that knew an earlier owner (restored from an older backup) trusts its successor, and a former owner cannot outbid its successor (a statement signed by an owner a chain shows had already handed the group on loses). The new owner signs the roster once the transfer reaches it. (3) **After a leave the owner re-signs.** `member_left` is the leaver's, so it cannot carry the owner's statement: the owner, applying it, sends `group_roster_statement` to the members. Wire: [WIRE § Owner-signed roster](../../modules/conversation/docs/WIRE.md#owner-signed-roster) (superseded here).

---

## G013 — Roster sync after restore: group_roster_request / group_roster_reply

**Date:** 2026-10-25  
**Status:** Accepted (Hongwei, 2026-10-25), with the amendments below; replies carry no `seen_epoch_from_you` (numbering is per pair, G010) — the check is only that the member list is current before sending  
**Decision:** A restored group where we are not the owner enters `syncing`: send `group_roster_request` to the owner and all members; any member replies with its stored owner-signed statement. The requester verifies the owner signature, takes the highest `roster_epoch`; the owner's own reply wins when it arrives. Sync completes on a valid reply to this `request_id`, not through `RequireNewerEpoch` (`GroupMembershipApply.cpp:105` rejects `inbound <= current`, so an unchanged roster, same epoch, would be dropped as stale). While syncing: receive yes, send no. `removed=true` marks the local group "you were removed", read-only. Owner's restored groups do not sync (the owner signs every change and the backup is rewritten on each). Re-invited groups do not sync (the `member_joined` snapshot is fresh).  
**Rationale:** The backup roster can be stale. Sending while syncing would encrypt to members removed after the backup (a leak) or leave the group looking joined while peers drop our messages.  
**Alternatives:** Trust the backup roster (leak above); sync only from the owner (blocks while the owner is offline); reuse `member_joined` snapshots (needs the owner to re-add us).
**Accepted amendments (Hongwei, 2026-10-25):** (1) **The owner checks too.** A restored owner asks like anyone else and adopts a newer statement it signed that a member holds — an owner restored from a backup written just before a removal would otherwise put the removed member back. (2) **Any incoming group message also starts the check** when one is not running: its sender is online to answer. (3) History recovery is out of scope — a later feature for 1:1 and groups alike (ask a peer; the peer chooses).
**Implemented (2026-10-29):** the latest request id stays open, so a later reply still applies when it wins (the owner's); a check unanswered for 15 s is asked again when a group message arrives, and every group still checking asks again when messaging comes up (the app quit mid-check). Request and reply ride the control lane (`MakeGroupRosterSyncFamily`): a restored device keeps none of the account cards it had, and a member's reply as a device copy (no `key_init`, so no `sender_card`) could not be verified there. A member still checking its own roster answers with its statement only (no `removed`, its roster may be stale); without a statement only the owner's `removed` counts. Groups ride in the local account backup as an optional `groups[]` in the sealed contents (no version bump; the app's DATA_LAYOUT, § Local account backup), rewritten on any roster change. *Later:* restore is unsupported in the product (the app's at-rest A011); groups will ride in the account locker instead (the app's multi-device project, M023) — the member check itself is unchanged. Lab: `group_restore_checks_members`, `group_removed_member_restores`, `group_restored_owner_takes_newer_roster`. **Amended (2026-11-04):** a check still unanswered is also asked again on a timer, after 15 s, 60 s and 5 min (`GroupMembershipWorkflow::kRosterReaskDelaysMs`; each re-ask only while that check still waits, `group_roster_sync::StillAwaiting`). The NAT lab (`restore_from_phrase`) showed a quiet group stuck checking, unable to send: the restored device asked before its new device list reached its peers, they answered sealed for the device they knew, and the control lane does not resend; with no member writing, nothing asked again.

---

## G014 — Group size limit 50 and refused accept

**Date:** 2026-10-25  
**Status:** Accepted (Hongwei, 2026-10-30); **implemented** 2026-10-30 — `kMaxGroupMembers`, the refusal in `ApplyInviteAcceptToRoster`, `group_invite_refused` ([WIRE § Group size](../../modules/conversation/docs/WIRE.md#group-size)). The invitee keeps the group's chat, read-only (sync state removed) with a line saying why, rather than deleting it.  
**Decision:** Limit 50, counting the active roster only (not pending invites). The owner refuses create/invite beyond 50. An invite sent while not full but accepted when full: the owner refuses the accept and sends `group_invite_refused` `{ group_id, invite_nonce, reason: "group_full" }`, so the invitee does not believe it joined. Kenneth decided 50.  
**Rationale:** Send cost is N pairwise ciphertexts per message (G008) and the `member_joined` snapshot carries every member's card; both grow with size. Without a refusal message the invitee, who creates its local group on accept, would show a group the owner never added.  
**Alternatives:** No limit; count pending invites against the limit (blocks invites that may never be accepted).

---

## G015 — Mentions in group messages

**Date:** 2026-10-30  
**Status:** Accepted (Hongwei, 2026-10-30), with the review amendments folded in (generic spans, composer names, held notifications, per-message marker, mute level, stated limits); **implemented** 2026-10-30 (phases m1–m6, [PHASES](PHASES.md)). — `@everyone` **amended by [G017](#g017--open-groups-roles-and-two-presets)** (implemented 2026-11-05): the owner and admins  
**Decision:**

| Part | Rule |
|---|---|
| Wire | New `ChatPayload` content type **6 `text_spans`**: the text, then up to 64 spans, each `kind`, a UTF-8 byte range and a length-prefixed body. Kinds today: **1 mention** (body: the member's `account_id`) and **2 everyone**. A kind a build does not know is kept and ignored, so later ones (links, a reply quote, formatting) need no new type. Layout: [WIRE § text_spans](../../modules/conversation/docs/WIRE.md#text_spans). A message with no span stays type 0. Mentions name **account ids**, never nicknames. |
| Receive | Structure errors reject the message (including more than 50 mentions, one account mentioned twice, two everyone spans). A bad range drops only that span (text shown normally). Membership of `account_id` and the owner check on everyone are made against the local roster **when displayed or when notifying**, not at decode. Mentions count in group threads only; in a direct chat the text shows plain. |
| Notify | Not muted: as for any group message. Muted and mentioned: notify **at most once per group per 60 s** — unless the user muted mentions too. Muted and not mentioned: silent, as today. Never for a mention from ourselves or from a contact we blocked, nor in a group that is **removed** (G013). In a group still **checking** its members (G013), or before its roster is known, a mention is **held**: decided when the check settles if the message is under 10 min old, else dropped. Messages from history sync never mark or notify. |
| Limits | At most 50 mentions per message (G014), 64 spans. All devices on the same build: unreleased, no backward compatibility; an older build shows "update to view". |

**Rationale:** A mention bypasses mute, so it must not rest on a nickname the receiver guesses (duplicate names, renames, a member who picks another's name). Account ids plus byte ranges let the receiver highlight exactly what the sender inserted; the public nickname keeps a private remark private. Spans with a kind and a skippable body make this the last text content type: what comes next is a kind, readable by older builds as plain text. Eligibility is not decided at decode because the roster can arrive after the message (a restored device, G013; a new member; a fresh owner transfer): a late roster then restores the highlights, and holding notifications while the roster is being checked keeps a restored device from either missing or misjudging them. A per-message marker stays right when a mention is deleted and lets the UI jump to it. The 60 s limit stops one member from flooding a muted group with mentions; muting mentions too is the user's way out of even that; history sync is excluded so a backlog cannot raise old alerts.  
**Stated limits:** (1) Each member gets its own ciphertext (G008), so a sender can give different members different spans — e.g. tell one member alone they are mentioned. Low harm; not detected. (2) The marker is per device: opening the chat on one device leaves the others' (no read state between devices yet). (3) A mention held past 10 min, or one whose roster never settles, is never notified (it still shows highlighted).  
**Alternatives:** Match `@nickname` in the text at the receiver (misattribution, bypasses mute on a guess); a mention-only content type (every later text feature costs another type and an "update to view"); put spans in a JSON tail (JSON is forbidden in signed/hashed bytes); check membership at decode (drops highlights when the roster is late); decide notifications once on arrival (a restored or new member misses them); a per-thread flag (stays set after the mentioning message is deleted); let any member use `@everyone` (spam of a whole group); no way to mute mentions (a muted group can still ring every 60 s).  
**Cross-link:** [WIRE § text_spans](../../modules/conversation/docs/WIRE.md#text_spans), G008 (per-member ciphertexts), G012 (owner-signed roster), G013 (roster check), G014 (size limit 50).

The Composer, Local, `@everyone`, Mute and Marker rows (what the user sees: the picker's names, the stored row, who may offer `@everyone`, the mute choice, "You were mentioned") moved to the app, with this id.

---

## G016 — The owner dissolves a group for everyone

**Date:** 2026-10-31
**Status:** Accepted (Kenneth, 2026-10-31); Hongwei may amend; **implemented** 2026-10-31 (the marker is `group_metadata.sync_state` `dissolved`, no new column; wire in [WIRE § Group dissolved](../../modules/conversation/docs/WIRE.md#group-dissolved))
**Decision:** The owner's choice is "dissolve the group", which ends it for every member. It replaces "dismiss on this device only" (G009) for a group with other members; leaving with a transfer stays as it is.

1. **Wire:** new membership `control_type` `group_dissolved`, sent by the owner as a DM to every roster member and carrying the owner-signed roster statement form (G012) with the group id and a `dissolved` marker, so a receiver checks it the same way as other owner events.
2. **Receiver:** only from the owner the signed roster names, in a group it is in. It empties the roster and marks the group dissolved. **The thread and its messages stay**, read-only, with one line. The composer is off; the user removes the thread when they want to. Late or repeated copies do nothing. Traffic for a dissolved group is dropped. An unanswered invite to it is void.
3. **Offline members** get it from the inbox like other membership events. A member who missed it and sends again gets no delivery from peers who dissolved; the inbox delivers the dissolve when they come back, and that is enough.
4. **Owner:** confirm once, then fan out and remove locally. If some sends fail, the rest still go; retries use the outbox.
5. **Solo owner:** same choice, nothing to send.

**Rationale:** On device test, an owner used "dismiss on this device only". The owner was removed from its own roster and its thread was deleted, nothing was sent, and the other members kept fanning out to it, so the group was left with no owner and silent drops. Kenneth: dissolving ends the group for everyone; each member keeps the chat with a line saying so, and deletes it themselves.
**Alternatives:** Keep the local dismiss (the case above); transfer only (a group can never end while one other member remains, and that member becomes owner unasked).
**Old apps:** an app before this does not know `group_dissolved`: it stores a plain system line in its direct chat with the owner (the DM's `display` text) and its group stays live for it; its sends are dropped by every app that dissolved, and it is told nothing more. The product is unreleased, so no shim.
**Tombstone:** none. The kept thread and the dissolved marker on the group are enough; a member who deleted the chat has no thread, so later traffic is rejected as for any unknown group.

Its wording (the line, the confirm) is the app's.

---

## G017 — Open groups: roles and two presets

**Date:** 2026-11-05
**Status:** Accepted (Hongwei, 2026-11-05) — **o1 implemented 2026-11-05** (roles, the preset in the owner's statement, `@everyone` for admins: [WIRE § Owner-signed roster](../../modules/conversation/docs/WIRE.md#owner-signed-roster)); the preset **takes effect with o4** (2026-11-05: members invite and rename per the preset, and the owner switches it). Amends G001 (owner-only invites) and G015 (`@everyone` owner-only). Phases [PHASES § O](PHASES.md#o--open-groups-g017g023).
**Decision:** Groups are **open by invite**: members may bring people in, and the owner and admins keep order. There is no group directory or public join (open by invite only, for now).

**Amended 2026-11-29 (Hongwei):** a group stays a private group; a directory and public join are for **communities**, a kind of their own chosen at creation, sequenced by a node ([pp-specs node-services NS006](https://github.com/people-post/pp-specs/blob/main/programs/node-services/DECISIONS.md#ns006--groups-by-kind-private-groups-and-communities)). G014's limit stands for private groups.

1. **Roles.** `owner` (one), `admin` (any number, appointed and demoted by the owner), `member`. Roles live in the owner's signed statement (G012, G018).
2. **Two presets, set by the owner:**

| Preset | Invite, make invite links (G021), bring guests into the group's call ([calls V062](https://github.com/people-post/pp-cpp-realtime/blob/main/projects/p2p-av-calls/DECISIONS.md#v062--guests-in-a-groups-call-labelled-brought-by-members-removed-by-owner-and-admins)) | Rename |
|---|---|---|
| **Open** (default) | any member | any member |
| **Managed** | admins and the owner | admins and the owner |

3. **The rest is fixed:**

| Action | Who |
|---|---|
| Send | everyone in the group |
| Remove a member (G020); remove a guest from the group's call | the owner and admins (admins: members only, not admins) |
| Re-admit someone removed (G020) | the owner and admins |
| `@everyone` | the owner and admins |
| Appoint / demote admins, set the preset, transfer (G009), dissolve (G016) | the owner |

The table is `GroupAllows` (`modules/conversation/GroupPermissions.h`), the one function every check calls.

4. **Every client enforces.** A receiver checks each change against the owner's statement it holds (G018) and drops what is not allowed. Each member gets its own copy of every message (G008), so a client that breaks the rules can still reach people one at a time; conforming clients do not show or apply what it sends.

**Rationale:** The product owner wants openness — anyone can bring their friends — with order kept by people the group trusts rather than a gatekeeper. Two presets cover the groups we expect (a circle of friends, a group someone runs) and stay explainable; separate knobs per action multiply the cases to build, test and explain. `@everyone` stays with the owner and admins in every group: it is the one thing that cuts through a mute (G015).
**Alternatives:** Owner-only invites (G001: every invite waits for one person); one setting per action (G017 as first written: 144 combinations); any member may also remove (a group could empty itself in a quarrel).

The preset's switch in the group's settings and its wording (what the user sees) moved to the app, with this id.

---

## G018 — Members and admins sign roster changes on top of the owner's statement

**Date:** 2026-11-05
**Status:** Accepted (Hongwei, 2026-11-05) — item 7 built (2026-11-05): the stream id has no epoch and keeps the sending device (`v1:g:{hash}:from:{device}`: since M022 a record holds copies at several pair epochs). **Items 1–6, 8 and 9 built and wired 2026-11-05 (o2)**: the engine, one apply path, `group_change`, the owner's fold, the change floor, the copy state and the catch-up ([WIRE § Owner-signed roster](../../modules/conversation/docs/WIRE.md#owner-signed-roster), [DESIGN § Wiring](DESIGN.md#wiring-o2-built)); the producers are `leave`, an admin's `remove`, and since o4 (2026-11-05) a member's or admin's `add` (its inviter's, G019) and `rename` (G017); since o5 `link_add` / `link_revoke` and the `add` of a join by link (G021). Amended 2026-11-05: the change floor (limit 3 below). Amended 2026-12-24 (accepted, Hongwei, 2026-12-24): kept changes and title versions (below). Amended 2026-12-25 (accepted, Hongwei, 2026-12-25): whose changes are held, and what a statement names (below). Amended 2026-12-25 (accepted, Hongwei, 2026-12-25): the bounds on a change (below). Phases [PHASES § O](PHASES.md#o--open-groups-g017g023). Extends G012 (the owner's statement stays the base) and amends G006 (members and admins commit their own changes).
**Decision:**

1. **The owner's statement stays the authority** (G012 as built: signed, linear by `roster_epoch`, with the owner chain). It holds the members, roles, the preset, the title, the removed list (below), live invite links, and the changes it folded in.
2. **Changes on top**, each signed by the **device** that makes it and checked against its account's card (item 9):

| Change | Signer |
|---|---|
| `add` (an account, with its invite or link) | per preset (G017); a re-admit: the owner or an admin |
| `leave` | the one leaving (not the owner: G009) |
| `remove` | the owner; an admin for members |
| `rename` (with a `title_version`) | per preset |
| `link_add` / `link_revoke` (G021) | per preset / the link's maker, admins, owner |

3. **Changes apply in any order with the same result**, so members agree without anyone ordering them:
   - **R1 — add and leave combine.** An account is in the group if an `add` of it stands and no `leave` or `remove` names that add.
   - **R2 — removal wins.** A `remove` of X names the adds of X it saw, and also voids any *member's* `add` of X it did not see. After a removal, only the owner or an admin brings X back, with an `add` that names the removal (re-admit). The statement keeps removed accounts in its removed list, so this holds after folding.
   - **R3 — a change counts while its signer may make it.** A change is valid if its signer may make it under the **latest owner statement this device holds** — not the one it was made under, so a demoted admin's backdated change gets nowhere. A signer's changes still count after the signer lost the right if something entitled kept them: the owner's statement folded them in, a `remove` of the signer lists them (the remover's device keeps the people they brought in), or the signer's own `leave` lists them.
   - **R4 — renames:** the highest `title_version`, then the higher role, then the lower change id.
   - **R5 — size:** adds beyond 50 (G014), in change-id order, are void; whoever signed one sends its invitee `group_invite_refused`.
   - **R6 — a device off the card.** A change signed by a device that the signer's newest card (the one this device holds) no longer lists counts only if it was folded or kept (R3). A device taken out of an account stops being able to act in its groups as soon as members hold the newer card.
4. **The owner folds** the changes it holds into its next statement when its device is online. The statement names what it folded, and devices drop those. Nothing needs the owner online: changes stand on their own until folded.
5. **Keeping members in step.** Each group copy carries, inside its ciphertext, the sender's statement epoch and a hash of the changes it holds. A receiver that differs asks for what it lacks on the control lane (the G013 request / reply, carrying changes).
6. **Newcomers check everything.** They get the owner's statement and every unfolded change, all signed: nobody, the member who added them included, can hand them a roster that is not the group's.
7. **The relay stops learning which group a copy is for (moved here from G023, 2026-11-05).** Today the relay sees each group copy's group id twice: `route.group_id` on the envelope (signed, in the clear) and the stream id `v1:group:{group_id}:{epoch}:{member}`, so it can map who is in which group and how busy it is. It needs neither — the relay treats the stream id as an opaque key and never reads the route. With o2, which already changes what each group copy carries inside its ciphertext (item 5):
   - **The group id moves inside each copy's ciphertext.** The copy is already authenticated, so it stays bound to its group; the receiver reads the group id after decrypting. The member check that rejects a non-member's copy moves from before decryption to just after it (one pairwise decrypt from a known sender).
   - **The stream id becomes** `v1:g:` + a hash of (group id, epoch, the two account ids). Both accounts and all their devices compute it, so history fetches keep working; the relay cannot (the group id is a 122-bit random value it never sees), and with the pair in the hash, Alice→Bob and Alice→Carol in one group look unrelated.
   - **Still visible:** that a record is a group copy (the `v1:g:` prefix), and N same-size copies at one moment (padding and jitter, later — G023).
   - **Cutover:** old and new clients cannot read each other's group copies, and group history stored on the relay under the old stream ids is not fetched again. Acceptable while the product is unreleased.
8. **Clean cutover** (unreleased product).
9. **Which key signs (decided 2026-11-05, Hongwei).** Two keys, by what the act can do:

| Signed with | Acts | From |
|---|---|---|
| The **device key**, checked against the account's card as messages are (the app's multi-device project, M021 §7) | every change: `add`, `leave`, `remove`, `rename`, `link_add`, `link_revoke` — all a member or admin does | any linked device |
| The **account key** | the owner's statement: appointing / demoting admins, the preset, folding changes in, `transfer`, `dissolve` (G009, G016) | today every linked device (all hold the account key); once M021 takes it off non-master devices, the master |

   A change names its signer's account and device and carries the signer's card when the receiver may not hold it (a change by someone who has since left, in a sync reply); the card proves itself (the account id derives from the account key that signs it).

**Stated limits:** (1) A change by someone the owner demotes or removes at the same moment, and that nobody kept, is dropped — even a removal. The owner chose to revoke them; what was dropped can be redone. (2) A stolen device can act in its account's groups — invite, remove — until the account takes it off its card and members hold the newer card (M021 limit 4); the remedy is G020's bulk actions. Until M021 takes the account key off non-master devices, a stolen device holds the account key too, so for an owner it can also sign the statement; option C limits the damage only from then. (3) **The change floor (amended 2026-11-05):** the statement names the folded changes only back to its `change_floor_epoch`, which the owner raises to its epoch − 32 as it folds (higher when it would name more than 512, amendment of 2026-12-24), and a change made against a statement older than the floor is dropped as too old. A change from a device that was offline across that many roster changes of the owner's (32 statements) is lost and must be redone. Without the floor `folded`, which rides every statement, would grow for the life of the group.
**As wired (o2, 2026-11-05) — choices the entry left open:** (a) A change is kept even when it is void (a removed signer's, a member's removal): the owner folds it so it stays void (item 4); it gets no line. (b) The catch-up (item 5) asks only the copy's sender, and only when the sender is ahead of us (a newer statement, or the same one with other changes): a sender behind us asks us when our copy reaches it. It does not stop sends (G013's check does). (c) The request carries only the hash, so the reply cannot know which changes the asker lacks: it sends every change it holds, paged by id (at most 64 and ~96 KB per reply, each signer's card once; the asker asks again after the last). (d) The owner's own removal stays a statement event (`member_removed`), but its `remove` is also signed by the owner's device and folded into that statement at once, so the `removed` entry has a real removal id for a later re-admit (R2). (e) Every statement the owner signs folds what it holds, at one past the held epoch when it says something new (two different statements never share an epoch); the owner folds 3 s after a change reaches it, at messaging start and before answering a member check. (f) A member removed by a change goes read-only (`sync_state` removed, G020 3), as one removed by the owner's event now does too. (g) Each held change keeps the card it came with; a reply's card is stored with each change of its signer.
**Amended 2026-12-24 — a kept change and a title version (accepted, Hongwei, 2026-12-24):**
- **R3, kept changes.** A change a `remove` of its signer lists counts only if its signer may make it under the latest statement, as every change; one the statement does not list acts as a member. The keep still stands in for the signer's place in the group and its device's on the card (R6).
- **R4, reach.** A title version more than 1,000,000 above the latest statement's does not count: in a `rename`, in the owner's `group_renamed`, or as the title a device keeps. The owner folds such a `rename` as it does others that do not count; a device whose statement is behind holds it until the one it lacks comes. A `rename` at the highest version within reach stands against others of the same role until the owner's next statement. A device with no statement has nothing to compare with, and takes the title as before.
- **R4, room.** When the title version has no room for further renames (above 2^63 − 1 − 2,000,000), the owner's next statement gives the title the version `roster_epoch` × 2^32, above every version of the epochs before it.
- **The owner's rename** goes out as `group_renamed` when its version is within reach and leaves room; else the owner signs a statement first, and a second one says the new title.
- **Of a title kept and a counting `rename` at the same version,** the `rename` stands, so renames made at the same time end the same on every device.

**Amended 2026-12-25 — whose changes are held, and what a statement names (accepted, Hongwei, 2026-12-25):**
- **Whose changes a device holds.** Those of accounts the group knows: the statement lists them, as members or as removed, or an add that counts brought them in, in still or out again. A change by anyone else does not count, and is not held, whoever hands it on. One that comes before its signer's add comes again by the catch-up (item 5) once the add is here. This narrows (a) under "As wired": a void change is kept until the owner folds it when the group knows its signer.
- **How many.** 512 of a group in all; none held is pushed out by another, and what there is no place for is refused. The count is of the whole set held, whatever order it came in:
  - *An ending* is a `leave` or a `remove` that counts. Each `add` held, and each member the statement lists, can be paired with one ending that undoes that add (R1, R2: it names it, or it is a removal and a member who is no admin signed the add), or is about that member. As many pairs are made as can be.
  - *The changes held, less the pairs,* are at most 224. A change that makes one more pair fits even so, up to the 512. A link that cannot be revoked in a full group then lets nobody in either: whoever joins by it needs an `add`.
  - *Of the 224,* at most 64 are changes a fold leaves held (no card here for their signer's device, a `link_revoke` of a link nobody holds), and at most 64 are by accounts that are neither members of the statement nor on the roster (removed ones among them). The second does not bind what a member hands on in a reply or a join bundle.
  - *Of the 224 too,* at most 64 are changes that say a later statement than the one the group has here (added 2026-12-25). Beside them there is room for the leave of everyone who is in, so nobody who leaves waits, and for one removal of each member the statement lists. A removal, on a later statement, of someone brought in since may wait for a place; the remover's device has it, and it comes again from there. The owner's next fold names all of them, whatever they do; only what no fold settles is refused. One refused comes again by catch-up, and once the statement it was made on is here it is a change as any other.
  - *So* whoever is in can leave, or be taken out by someone who may, and so can everyone brought in since: there is an add or a statement place of theirs with no ending. And whatever one device holds, another with room takes whole, in any order; only a change that waits for its signer's add, or an ending that counts by a `keeps` not here yet, comes again by the catch-up.
- **What a statement names.** At most 512 changes in `folded`: about 57 KB, less than half of a message. When a fold would name more, the owner raises the change floor as far as that takes, up to the epoch of the statement before; what was made before that one is then settled without a name. A device holds as many changes of a group in all, so one fold is always of everything the owner holds. An app that knows none of this reads such a statement as any other.
- **An ask that changed nothing** (item 5) goes again for the same two states after 30 s, then 5 minutes, then once an hour.
- **Stated limits of the places:**
  - One member can use the 224 alone. Everyone's renames, adds and links are then refused until the owner folds; leaves and removals that take someone out are not.
  - A leave or removal can stop counting after it came: its device leaves the signer's card, or its signer is out and nothing kept it. Who it took out is back, and taking them out again uses another place, while the first stays held. Renames, adds and links are then refused sooner, and if it happens again and again all 512 can fill: a leave or a removal is refused too until the owner folds.
  - A leave or removal whose signer's card is not here takes nobody out yet and has one of the 64. An app sends its card with its first change.
- **Other stated limits:** a change by a new member can show a little later than the change that brought them in: up to 30 s, or at the next group message. While the floor stands higher than 32 statements back, a change made against a statement below it is dropped as under limit (3): at the most, one made two statements or more before the newest, from a device that was offline or whose change was slow to arrive, a `leave` and a `remove` too. No app makes such a change again by itself. Who removed someone sees them listed again and has to remove them once more; who left is out on their own device but still listed on the others', until the owner or an admin removes them.

**Amended 2026-12-25 — the bounds on a change (accepted, Hongwei, 2026-12-25):**
- **A change has bounds,** and one past them is malformed: it is refused as a forged one is, and one held from before is dropped. No kind and no field is without one:

| Field | At most |
|---|---|
| `signer`, `member` | an account's name: `account:`, then 1 to 43 characters of base64url |
| `group_id` | `group:`, then 1 to 64 letters, digits, `-` or `_` |
| `signer_device`, `invite_nonce`, `link_id`, `secret_hash`, `readmits`, each id in `adds` and `keeps` | 1 to 64 letters, digits, `-` or `_`; empty where the kind may leave it out |
| `adds`, `keeps` | 256 ids each |
| `title` | 256 bytes |
| the extension area (the picture and slots) | 4 KiB |
| `signature` | 8 KiB of base64 |
| the card a change carries | 48 KiB: its texts and its extension area, and 64 bytes more for each device and relay |
| what the device signs, all of it | 40 KiB |

- **The owner's next statement keeps to them too.** What cannot be an account's name is left out of its members and its removed list, and a link whose id or secret hash is no id out of its links. No change can name them again.
- **Scope:** the bounds hold on a device that runs a version with them; a group's statement keeps to them once its owner's device does.

**Rationale:** Any-member invites (G017) cannot each wait for the owner's device. The first version of this entry made the roster a general log of changes that named the changes before them, merged by rank; review found it hard to build and to keep correct, with two holes: a demoted admin could sign removals that claimed to precede the demotion and every member would keep them, and a newcomer started from a snapshot signed by whoever added them, who could forge it. Keeping the owner's statement as the base and allowing only changes that combine in any order closes both — R3 checks every change against the latest statement, and a newcomer verifies everything — and leaves set operations to build and test instead of a merge of branches.
**Signing keys, rationale:** Everyday openness must work from the phone in someone's hand, so changes use the device key, the path messages already take. The acts that cannot be undone — handing the group over, dissolving it, changing who is in charge — stay behind the account key, which M021 means to keep on one device; a stolen phone then cannot seize a group. Account key for everything (rejected: members could invite only from the master once M021 lands, and a stolen device could sign anything as the account until the key — and with it the account id — changes); device key for everything (rejected: a stolen phone could dissolve or transfer an owner's group, and the statement would have to carry the owner's card to stay checkable offline).
**Alternatives:** A general log with merge rules (the first version: the holes above); admins only propose and the owner's device commits (the owner stays a bottleneck); MLS (a group key would cost G008's property that a removal takes effect at once).

---

## G019 — Members invite; the invitee consents; who brought whom is shown

**Date:** 2026-11-05
**Status:** Accepted (Hongwei, 2026-11-05) — **implemented 2026-11-05 (o4)**: invites per the preset, the accept to the inviter, whose device signs the `add` and sends the newcomer the join bundle (`member_joined` with the owner's statement, the changes and the members' cards, checked by the newcomer before it keeps anything), the invite's `member_count` ([WIRE § Owner-signed roster](../../modules/conversation/docs/WIRE.md#owner-signed-roster)). Phases [PHASES § O](PHASES.md#o--open-groups-g017g023). Amends G001 and G006 (the invite is accepted by the member who sent it, not only the owner).
**Decision:**

1. **Who may invite:** per preset (G017). In a Managed group a member asks an admin in the chat; there is no suggestion protocol.
2. **The invitee consents, as today.** The invite is a DM from the inviter; the invitee's own `group_invite_policy` applies (default `contacts_only`, G007; `everyone` since 2026-11-11, the app's privacy P007): a friend's invite reaches you, a stranger's does not. Accept goes back to the inviter, whose device signs the `add` (G018) and sends it with the newcomer's card to the members, and the statement, the changes and the members' cards to the newcomer, as `member_joined` does now.
6. **The limit is the size limit** (G014). No per-member invite count: a modified client would skip it; the remedy for a flood is G020's bulk removal of everyone one member added.

**Rationale:** Openness on the group side and consent on the person's side: anyone can bring a friend, nobody is put in a group they did not accept. Showing who added whom keeps an open group accountable without a gatekeeper. Hiding the member list until a join keeps members from being shown to everyone who is merely invited.
**Alternatives:** Owner-only invites (G001); an approval step for members' invites (a protocol and a UI for what asking in the chat already does); auto-join without accepting (shares a profile without consent); show the member list on the invite (exposes members to every invitee).
**As wired (o4, 2026-11-05) — choices the entry left open:** (a) **The join bundle is `member_joined`** sent by the inviter to the newcomer (not a new `group_join_bundle`): it already carried the members' cards and the owner's statement, so the owner's own invites and a member's share one newcomer path — the newcomer checks the statement for the owner the invite named (`owner_identity`, new on the invite) and the roster the statement and the carried changes give, before it keeps anything, whoever sent it. (b) The owner's own accept stays its statement event (`member_joined` to the members with the statement re-signed, `added_by` the owner), as the owner's removal does; only members and admins sign an `add`. (c) An accept the inviter can no longer honour — the preset went Managed, the inviter was demoted, the invitee was removed meanwhile — gets `group_invite_refused` with a new reason `not_allowed`; a re-invite of someone already in is answered with the bundle again (it resyncs them), with no new add. (d) A member's invite of someone on the removed list is refused on the inviter's device; an owner's or admin's is a re-admit, its `readmits` the statement's removal, else the held removal that counts. (e) A bundle with no statement is taken only from the owner we know (an owner that could not sign), as members take its `member_joined`.

Items 3–5 (what the user sees: the invite's preview without the member list, "Joining shares your profile with N people.", "Alice added Carol" and "Added by") moved to the app, with this id.

---

## G020 — Removing a member: order, notice, re-admit

**Date:** 2026-11-05
**Status:** Accepted (Hongwei, 2026-11-05) — items 1–3 built for admins with o2 (2026-11-05): an admin's removal is its signed `remove` (G018), to the remaining members first, the removed chat read-only. **Items 4–6 implemented 2026-11-05 (o4)**: re-admit (an owner's or admin's invite of someone removed signs an `add` naming the removal; a member's is refused here and void elsewhere); the bulk removal of everyone one member added (owner, admins) and the bulk re-invite of everyone one admin removed (owner) ([WIRE § Owner-signed roster](../../modules/conversation/docs/WIRE.md#owner-signed-roster)); phases [PHASES § O](PHASES.md#o--open-groups-g017g023). Extends G009 (2): admins may remove members too.
**Decision:**

1. **Who:** the owner removes anyone but itself; an admin removes members, not admins or the owner (G017).
2. **Order.** The `remove` goes to the remaining members first, then to the person removed. Until a member applies it, that member still sends the removed person copies; sending to the people who stay first shortens that window, and the state carried on every message (G018 5) closes it.
5. **Re-admit, no ban list.** Someone removed can be brought back only by the owner or an admin (G018 R2); a member's invite of them is void. That keeps a friend from re-adding them a minute later without a ban list to keep.
6. **Bulk remedies** (owner and admins): **remove everyone Alice added** — for a member who filled the group with throwaway accounts; **re-invite everyone Bob removed** — after an admin removed people they should not have (the owner demotes Bob; what Bob removed and the owner had not folded is void already, G018 R3; the rest are re-invited, and each accepts again).
7. **Calls.** Someone removed from the group drops out of the group's live call (calls [V053](https://github.com/people-post/pp-cpp-realtime/blob/main/projects/p2p-av-calls/DECISIONS.md#v053--group-calls-behave-like-teams--signal-join-while-it-lasts-stay-when-alone-removal-ends-your-part), [V058](https://github.com/people-post/pp-cpp-realtime/blob/main/projects/p2p-av-calls/DECISIONS.md#v058--call-control-is-live-on-the-control-lane-group-calls-ride-the-groups-roster)), unchanged.

**Stated limits:** Someone removed can come back under a new account through a member's invite; in an Open group only switching to Managed stops that (a ban list would not either). A stolen owner account has the whole group, dissolve included; that is the account's recovery to solve (recovery phrase, linked devices), not the group's.
**Rationale:** Pairwise copies (G008) make a removal take effect for content as soon as each member applies it, with no group key to rotate; what is left is the window before members hear of it, which ordering and the carried state shorten. Telling the person is honest: starving them silently is noticed anyway. Re-admit by admins replaces ban / unban with one rule. The bulk actions are the human remedy for the abuse an open group invites, one tap instead of forty.
**Alternatives:** Remove silently; any member removes (G017); a ban list with unban (more state and changes, and new accounts get around it anyway); removing the people an inviter brought along with them (punishes people for who invited them).

Items 3–4 (what the user sees: the removed person's notice and read-only chat, the removal's confirm copy) moved to the app, with this id.

---

## G021 — Invite links

**Date:** 2026-11-05
**Status:** Accepted (Hongwei, 2026-11-05) — **implemented 2026-11-05 (o5)**: the link's text, `link_add` / `link_revoke`, links dying with their maker, the join request / preview / refusal / confirm on the control lane, the answerer's checks and its 20 an hour ([WIRE § Owner-signed roster](../../modules/conversation/docs/WIRE.md#owner-signed-roster)); see *As wired (o5)* below. Amended 2026-12-25 (accepted, Hongwei, 2026-12-25): how many links a member has (below). Amended 2027-01-01 (accepted, Hongwei, 2027-01-01): how long a link lasts (below). Phases [PHASES § O](PHASES.md#o--open-groups-g017g023).
**Decision:**

1. **Who may make one:** per preset (G017).
2. **A link carries** a random link id and secret, its expiry, and the account of the member who made it — **not** the group's id, name or members. A `link_add` change (G018) puts the link id, a hash of the secret, the expiry and an optional use limit in the roster, so every admin knows it and can revoke it (`link_revoke`). Default expiry: 7 days.
3. **A link lives while its maker is in the group:** when the maker leaves or is removed, their links stop working, whatever their expiry.
4. **Joining.** Opening the link sends a join request (link id, secret) to its maker. The maker's device checks the secret, the expiry, the uses, revocation, the removed list (G020) and the size limit; only then does it show the group's name and member count, and on the joiner's confirm it signs the `add`. If the maker is offline the request can go to an admin, who has the link from the roster.
5. **Rate.** A link's answerer takes at most 20 join requests an hour for it.
6. **No server.** Nothing resolves links; a link is only bytes between people.

**Stated limits:** Whoever holds a link learns the account of the member who made it. A leaked link lets strangers join until it expires or is revoked; admins remove (G020).
**Rationale:** Bringing a friend should not need the friend to be your contact first. A link that names neither the group nor its members leaks nothing to someone who only sees it, and keeping links in the signed roster lets any admin see and revoke them.
**Alternatives:** Links through a server (a lookup service that sees every join); links that name the group and preview it without the secret (leaks the group to anyone who sees the link); approval for every link join (friction in an open group; a Managed group already limits who makes links).
**As wired (o5, 2026-11-05) — choices the entry left open:** (a) **The request goes to the maker only.** Item 4's "else an admin" cannot be built: the link names only its maker (item 2), and a stranger knows no admin. A link works while one of its maker's devices is online (the request is an account copy: any of them answers); the joiner learns after 15 s that the maker may be offline. (b) **The preview names the group's id and owner** besides its name and member count — to someone whose secret checked out, about to be able to join — so the joiner takes the join bundle as for an invite: the statement must verify for that owner, and the bundle is taken only from the answerer of a join it confirmed (the join's record is an accepted invite from the answerer under the request id). It names the answering device too: the confirm names it, so one of the maker's devices admits. (c) **A link's uses are signed into the statement** (`links[].uses`: the adds carrying its id the owner folded) and counted in the roster with the held ones; the answerer refuses at `max_uses`. The engine does not void an add over the limit (two devices answering at once can pass it by one). (d) **The answerer signs the `add` with `link_id`**, the owner too (its fold takes it in a few seconds later) — never a re-admit: someone removed is refused `removed`, whoever answers. (e) **Its own family** (`group join`), not the roster check's: its peers are strangers, and nothing in it may assume a member. (f) **Refusal words**: `expired`, `revoked` (revoked, or its maker out), `used_up`, `removed`, `group_full`, `rate` — each sent only once the request's secret matched. **A request for a link the device does not know, or with a wrong secret, gets no reply** (amended 2026-11-05, before merge: it first answered `unknown`, which let a stranger make our devices write to any account and learn whether a link exists); dropped requests are counted together and logged at most once a minute, without the requester or the link, and the rate is counted only after the secret matched. The joiner then hears nothing within 15 s. A link this device made that the roster no longer names (its revoke folded away, the maker left, the group gone) reads `revoked`, or `expired` past its expiry; a link past its expiry is refused on the joiner's device without asking. (g) **The secret is kept** where the link was made, encrypted under the profile's data key (the app's store behind `IGroupInviteLinkStore`), to show the link again; anyone answers by its hash. Not in the account locker: another device of the account answers, but cannot show the link. (h) **Rate and open previews** are per device and in memory (20 requests an hour per link; at most 256 previews waiting, each forgotten after 10 minutes): a restart forgets them.

**Amended 2027-01-01 — how long a link lasts (accepted, Hongwei, 2027-01-01):** the longest life of an invite link is 7 days.

**Amended 2026-12-25 — how many links a member has (accepted, Hongwei, 2026-12-25):**
- **A member has at most 2 live links in a group** (`kMaxLiveLinks`). The links of the owner's statement come first, then the `link_add`s not folded yet, by change id. A `link_add` past them does not count, and the owner settles it, as an `add` past 50 members (G018 R5).
- **What frees a place:** a `link_revoke` that counts, at once; the maker's leave or removal; the owner's next statement, which leaves out a link that expired. Until then an expired link holds its place: no device's clock decides which links count.
- **A `link_revoke` is never refused for this,** and one of a link that has no place is settled with it.
- **A link of a statement is never dropped only for being one too many.** When the owner's next statement would not fit a message, it leaves out links of makers who have more than 2, those that expire first, and no more than it takes.
- **What the app does:** it revokes its account's own expired links when a new one needs their place, and makes no third. When someone else revoked a link of ours, it makes no new one in that place until the owner's statement no longer has the link.
- **Stated limit:** a link made in a place a revoke has freed can reach the owner before that revoke. The owner's next statement then settles it as one too many: it stops working on every device alike, its maker's app no longer lists it, and it has to be made again.

Item 6's display (the link as text or a QR code, the scan flow, the "Invite link…" sheet) and what the joiner is told (what the user sees) moved to the app, with this id.

---

## G022 — Make a group during a call

**Date:** 2026-11-05
**Status:** Accepted (Hongwei, 2026-11-05), **amended 2026-11-05** (the consent rule below) — **o3 implemented 2026-11-05**: the invite's `context` / `call_id` and the consent gate ([WIRE § Group made during a call](../../modules/conversation/docs/WIRE.md#group-made-during-a-call)); phases [PHASES § O](PHASES.md#o--open-groups-g017g023).
**Decision:**

5. **The live call is left alone.** It does not become the group's call: group calls drop people who are not in the group (V053), and someone who chose not to join must not lose the call. The next call from the group is a group call.

**Amended 2026-11-05 — consent for people met in the call.** The people in a call are often not contacts of the one who makes the group (someone else added them to the call), and the invitee's own `group_invite_policy` (`contacts_only` by default then, G007 / G019 2; `everyone` since 2026-11-11) would refuse their invite. So: an invite with `context: "call"` and a `call_id` passes `contacts_only` when this device is **in that live call right now with the inviter in it** (both joined, the call not ended). A blocked inviter is still refused, and `nobody` still means nobody. It stays the ordinary invite — nobody is added without accepting — and the maker invites by account, from the cards the call brought. The conversation never names calls: the gate asks through a port (`GroupInviteGate::InLiveSessionFn`) that the product layer fills from the calls (`InLiveCallWith`, pp-cpp-realtime's `modules/calls/CallSessionQueries.h`). The invites made in a live session are held in memory only (`GroupInviteGate::InvitesInSession`: a call does not outlive the app; the invite card stays in the direct chat).

**Rationale:** People often grow a 1:1 call into a small group call and then want to keep talking as a group. Turning the call into an invite with one tap keeps the consent of each person and reuses what exists. Being in a call together right now is the invitee's own recent choice to talk with the inviter, which is what `contacts_only` stands for; it is narrow (that call, while it lasts) and the invitee still decides.
**Alternatives:** Add everyone automatically (no consent; a group lasts and shares profiles, a call does not); attach the live call to the new group (drops whoever has not joined yet); leave the policy alone (a group made from a call would reach only the maker's contacts — most often not the person someone else brought in); let any shared call ever count (stale: a call long over is no consent now).

Items 1–4 and 6 (what the user sees: "Make a group…" on the call screen, the picker with the call's people, the banner in the call, the group's first line) moved to the app, with this id.

---

## G023 — Privacy in open groups: history from the join; the relay's view comes later

**Date:** 2026-11-05
**Status:** Accepted (Hongwei, 2026-11-05). Item 1 needs no work; item 2 moved into O (G018 item 7); item 3 is a follow-up outside O (the app's privacy project). Amends G003 (full backfill on join).
**Decision:**

1. **A newcomer sees messages from when they joined.** G003's full backfill was never built (there is no `history_visibility` in the code), so this is what happens today; it becomes the rule, with no setting. In an open group people come in whom the earlier members never picked, and what members wrote was shared with the people present then. A group option for full history waits for history backfill (a later feature for 1:1 and groups alike, G013).
2. **The relay's view of groups — moved into O (G018 item 7, 2026-11-05).** A closer look found it needs no relay change (the relay treats stream ids as opaque and never reads the route), and o2 already changes what each group copy carries inside its ciphertext, so it ships with o2 as one cutover for group copies.
3. **Follow-up — message requests** for direct messages from people who are not contacts, group members included: an open group hands your card, and its relay route, to people you do not know. The app's privacy P007 left strangers' messages open until a requests list exists; that list is privacy work, not O. Until then, Block is the remedy.

**Later:** padding and send jitter, so N copies of one message at the same moment, of the same size, do not stand out.
**Rationale:** Openness is about who can come in, not about what was said before they came or what the relay can see. Item 1 costs nothing; item 3 is work other features share, so it gets its own design rather than riding in this one.
**Alternatives:** Full history by default (shares members' past messages with people they did not pick); fold items 2 and 3 into O (a wire and relay change, and a new inbox, inside a group feature).

## G024 — The group's picture rides a rename; the bytes are a sealed blob

**Status:** Accepted (Hongwei, 2026-12-24)

**Context:** People want to set a group's picture. The picture's bytes go to a relay's store (pp-specs `contracts/relay/STORE.md`); the group's state has to say which picture it is, in a way an app from before this accepts. What such an app does, run on v0.51.1:

- A `group_change` of a kind it does not know is "made by a newer app": it is not held, so that device's changes hash differs from the others' for good.
- A signed change or statement with a non-critical extension entry it does not know verifies, and the entry is kept.
- As the owner, it folds such a change and signs its next statement without the entry (`OwnerDraft` builds the statement afresh). Every other device then drops the change, as folded.

**Decision:**

1. **The carrier is a `rename` that repeats the title.** Setting a picture is a signed `rename` with the title and `title_version` of the statement its signer holds, and the picture's extension entry. By R4 such a rename is superseded: no title changes and no line is shown. A group whose title was never changed is at version 0, which a rename may not say; there the change says the title the device shows, at 1, so that when it ties with a rename the device has seen, the title is the same whichever wins. An older app then shows a line, "Group renamed to" the name it has: for the first such change, and again when a later one wins the tie at 1, until the owner's next statement, which is at version 1 and ends it. An app from this version writes no such line. The owner sets a picture the same way, by a signed change.
2. **R7 — the picture.** The candidates are the latest statement's entry, and every held change that carries an entry, passes the test in 3 and has an `icon_version` above the statement's. The highest `icon_version` counts, then the higher role, then the lower change id. With no candidate the group has no picture. R7 never reads the title fields, and R4 never reads the entry: a rename that changes the title and carries a picture is judged twice, each on its own. The picture is a function of the statement and the changes held, in any order: two devices with the same set show the same one (a property test, as for R1–R6, with a removal and a leave of the signer both before and after the picture is folded).
3. **When a picture change counts.** By R3 as it stands, for the action `rename`, against the latest statement: its signer is in the group and its role may rename under the preset; or a valid `remove` of the signer, or the signer's own valid `leave`, lists it in `keeps`. No new route: every app, older ones too, lists the signer's unfolded changes there, a picture among them. On either route the signer's role in the latest statement has to allow a rename under the preset. Two things differ from other changes, for the picture only:
   - **Folded:** a change the statement names in `folded` is still judged, by the same test, while the statement carries no entry with its version or a higher one. Being folded proves nothing (the owner folds void changes too), so it adds no right: once the signer is out of the group, or may no longer rename, the change stops counting.
   - **The change floor** does not apply. It bounds the list of folded changes; whether a picture change counts never depends on that list. Someone who joins later checks it as anyone does: the signature, the signer's card (the change carries it), and the signer's place and role in the statement they hold. A signer who passes that could as well sign a new one.
4. **What a device keeps and hands on.** After a fold it keeps the one picture change that counts, until a statement carries its version or a higher one, or it stops counting. It hands the change on with the roster. The changes hash leaves it out, so it agrees with an older app's. An older app drops it on arrival.
5. **No entry says nothing.** A statement without the entry leaves the picture to the changes held. Taking a picture away is an entry with a version and no blob.
6. **The owner folds it.** An owner's app from this version puts the picture that counts into its statement, and carries every other entry of the statement before it. When the picture does not fit beside those (the extension area holds 4 KiB), the area stays as it was and the picture stays with its change, which devices keep (4).
7. **The bound on versions.** An `icon_version` more than 1,000,000 above the statement's does not count.
   - *An owner with this version:* its next statement carries the version that counts, the window moves up with it, and anyone who may set a picture can again.
   - *An owner on an older app:* the window never moves. A member who signs its top holds the picture against other members. An admin or the owner undoes it at any time by signing the same version (the higher role counts), and so does an update of the owner's app. Removing the member undoes it too, but when depends on the order:
     - the picture change is folded already: at once, since the `remove` can list only unfolded changes and the signer is out;
     - it is not folded yet: when the owner has folded the removal. Until then the `remove` lists it in `keeps`, so it still counts.

     A signer who leaves is the same case, by their own `leave`. (With an owner on this version, a picture that counts when the owner folds goes into the statement and stays; the window has then moved up.)
8. **The entry** is type `0x0008`, `group_picture`, not critical, in the group statement and the group change only (the registry of extension types is shared by every signed object). Its value: `icon_version`; the blob id and length; the seal, XChaCha20-Poly1305 with a key and a nonce of its own; the image type (JPEG, PNG or WebP); and the relays that hold the blob, at most 4. The sealed bytes are at most 128 KiB, which a 512-pixel picture fits. A reader refuses a longer one before asking for it. The blob id is read as 33 bytes with a scheme that is not 0; which schemes an app can fetch is the blob's layer, not the entry's: a picture of a scheme an app does not know counts there too, and shows the initials.

   **An entry that is not as said here says nothing.** A value that does not read exactly (a length past its end, bytes left over, an unknown image type), a blob over 128 KiB, more than 4 relays, or an entry on a change that is not a `rename`: the change or the statement is taken as it would be without it, and the entry is kept as bytes. It never refuses the object: an older app holds that change, and the changes hashes must agree. The vectors have a case of each, with the outcome "held, no picture said".

   So another image type or a larger picture cannot be added to this entry later: older and newer apps would disagree on which picture counts. Such a change takes a new entry type.
9. **The blob** is held by the account that set the picture, at one relay it uses, for as long as that relay allows. When it uses a relay the app comes with, that one: it is the only relay every reader fetches from without being asked (10). Otherwise the first of its relays that offers what follows. The hold is renewed while that picture is the group's, and released when another counts. It is sealed, and readable by anyone who has its id: members use different relays, and an unsigned read does not tell the relay which account reads. A relay that does not offer that is not used. When none of the account's relays does, setting a picture is refused with that reason, rather than a picture only some members can read.
10. **Where a device fetches without being asked:** only from a relay it already uses, or one its app comes with. The entry's relays say which of those to ask, in order; it skips the others. This is today's rule for a file in a group: a holder that is not one of the reader's own relays is never contacted. What the entry names is a member's word, and asking a relay tells it the reader's address, so the entry alone never makes a device connect. Such a picture shows the initials. Fetching it from the relay named, when the person asks for it, is a later step.
11. **Cost.** A device fetches only the picture that counts, once per blob id, and keeps it. Without being asked it fetches at most one picture per group in 10 minutes, the one that counts when the time is up. The image is decoded as any picture from outside, with a bound on its pixels; one a device cannot decode shows the initials there. So whoever may rename the group can make each device fetch at most 128 KiB in 10 minutes for it, for as long as they keep changing the picture.

**Alternatives:** a change kind of its own (older apps refuse it and drift apart); a field in the statement only (a member could not set it, and an owner on an older app would erase it); the picture's bytes in the change (every copy of the roster would carry them).

**Limits.** Where devices can show different pictures, or none:

- *The owner is on an older app and a device missed the change:* it shows the picture once someone who holds the change hands it on. A device handed an older picture change first shows that one until then.
- *The owner is on an older app and the one who set the picture leaves, is removed, or may no longer rename:* the picture stops counting for everyone (at once or at the owner's next fold, 7), and the group shows the initials until someone sets one. With an owner on this version it stays.
- *The owner is on an older app and the picture that counts stops counting:* a device that held it kept only that one, and shows the initials. A device that never held it still holds the picture before it, and shows that one until someone sets a picture.
- *A picture that counted stops counting and an earlier one counts again:* its holder let the earlier one go when the later one counted, so a device that has not kept it shows the initials.
- *Devices with different statements* can differ until the later one arrives, as for the title.
- *Older apps* show no picture.
- *The relay dropped the blob* (the account that set it is gone, or its time there ended): devices that have the picture keep it; others show the initials until someone sets one again. The owner's app could hold it as well; that is a later step.
- *At the same moment:* of two pictures one counts, by R7. In a group never renamed, a picture and the first rename tie at version 1, and the rename can lose.

---

## G025 — A group's slots: what this version carries for later ones

**Status:** Accepted (Hongwei, 2026-12-24)

**Context:** The picture (G024) is the first thing a group owns that is not its roster: a rule of the group says who may change it, a signed version says which one is current, and somebody's account keeps the bytes. Others will follow, a pinned message or file first. Without this decision, an app that knows the picture and not the next one would, as the group's owner, fold its change and sign a statement without it, as an app from before G024 does to the picture. So the version that brings the picture also carries what it does not know yet.

**Decision:**

1. **A slot is an entry type.** Twelve types, `0x0200` to `0x020b`, not critical, are the group's slots, in the group statement and on a `rename` only. Each means that slot of a group from now on. What a slot is used for is listed in the registry of extension types when it is given out, and never changes after; none is given out here. The picture keeps its own type, `0x0008`, and its format.
2. **What every app reads of a slot:** its value is `u64 BE version`, then bytes that belong to the slot's use; at most 240 bytes in all. The bytes after the version never change which entry counts: an app that knows the use and finds them wrong shows nothing for the slot, and still counts, keeps and folds the entry as any other app does. A value under 8 bytes or over 240, or one on a change that is not a `rename`, says nothing. An empty slot is a version with no bytes after it.

   The 240 bytes and the twelve slots can never be raised for these types: this version reads a longer value as saying nothing. A use that needs more puts it in its blob.
3. **The picture's rules hold for each slot on its own:** R7 with its window, when a change counts, what a device keeps after a fold and leaves out of the changes hash, no entry says nothing (G024 2–5, 7). A change may carry several entries; each is judged alone, and a device keeps a change while it counts for any of them. An app follows these rules for all twelve, those it has no use for too.
4. **Who may change a slot depends on its type alone,** so that every app agrees whether it knows the use or not:
   - `0x0200` to `0x0207`: whoever may rename the group.
   - `0x0208` to `0x020b`: the owner and admins, under any preset.

   The role is the signer's in the latest statement, on every route by which a change counts, as R7 reads it to break a tie. An admin made a member again: their change stops counting with the statement that says so, unless a statement carries the entry already. A later version cannot narrow a type's right, so the second group is set apart now.
5. **The owner folds every slot,** known or not, with the bytes as they came. The statement's extension area holds 4 KiB; the picture and twelve full slots take 3194 bytes. Entries that do not all fit: the owner's app chooses which go in, and the others stay with their changes. No other device checks that choice, so a later version may choose differently. A change that repeats the title and carries a slot's entry gets no "Group renamed to" line in this version.
6. **Which one is current and who keeps the bytes are two things.** A device's store of a group's assets is by group and slot. Who keeps the bytes may change later; how is not decided here. The blob id stays the same whoever keeps it.

**What the first use needs from slots, checked:** pinned messages and files.

- Several at once: each in a slot of its own, so two made at one time in different slots both stand.
- A pointer to a sealed blob fits: blob id, length, key, nonce and four relays are 226 bytes of the 232.
- It reaches people who join later: a statement's entry does, and so does a change handed on with the roster. That people who join later see what is pinned, from before they joined too, is agreed (Hongwei, 2026-12-24), an exception to G023 1 that the pins' own decision makes.

**Alternatives:** a new type for each use, when it comes (an owner on this version would erase it); one entry with the list of what is pinned (of two changes at one time one is lost); slots without a common start of their value (an app could not judge what it does not know).

**Limits.** Under an owner from before this version, slots have the limits the picture has (G024). Such an app shows a line for a slot's change as G024 1 says for the picture's: only in a group never renamed, and only until the owner's next statement.

---

## G026 — What gives way in a full statement: the removals from before

**Status:** Accepted (Hongwei, 2026-12-25)

**Context:** The owner's statement lists every account removed and not back. R2 is judged by that list: a member's add of one of them does not count, and no link lets them in. The statement travels as one message, so it has a most.

**Decision:**

1. **The most.** An encoded statement is at most 82,136 bytes: what a relay keeps as one record when our account card has gone ahead of it (MESSAGE_ENCRYPTION), less 9,000 for what goes with it in one message. It is the same for every owner and either way of sending.
2. **What gives way, in this order,** and only while the statement is over the most (G027 has the list as it is now, with more links in it):
   - links of a maker who has more than two, the first to expire first (G021);
   - the names of the changes folded: the change floor goes up to the statement's own epoch. Named are only changes that say a later statement. A change made on an earlier statement and still on its way is then too old: whoever made it has to do it again;
   - accounts removed, until 6 KiB are free for names: the ones in this statement, and those of the next folds. Those the statement before listed go first, then those removed since; of each, by the ids of their removals, the lowest first.
   - names of the changes that say a later statement, when those 6 KiB do not hold them, since a name is for one statement and a removal is for good: first those whose signers the statement lists neither as members nor as removed, since a device holds no change from an account the group does not know. Another one is taken in without its name; it stays held, and the next statement, soon after, names it.
3. **What it means for a person:** someone removed before, whose row went, is to the group as someone who was never in it: a member may invite them where members may invite, and a live link lets them in. An owner who minds can let only admins invite.

**Which of the older ones go is not by age.** The signed list is sorted by account and does not say who has been out the longest. The ids of the removals serve as the order because every device of the owner's then leaves out the same accounts, and nobody can choose a place in it by choosing an account.

**Alternatives:** the order kept in the statement, as an entry of its extension area (one more signed entry for every app to carry, for a choice among old removals); every removal below the floor goes (that is all of them, whoever was removed a minute ago too: the floor makes old adds too old, and not a new one).

---

## G027 — A group is handed on six times; then to one past owner

**Status:** Accepted (Hongwei, 2026-12-25). Confirmed 2026-12-26: the limit stays, and is taken up again only if real groups meet it.

**Context:** The owner's statement carries the hand-overs, each signed by the owner who gave the group up, so that a device that knew any earlier owner can follow to this one. A hand-over takes 7,216 bytes of a statement's 82,136 (G026) and never gives way. In the app an owner who hands the group on leaves it.

**Decision:**

1. **What a statement carries of the chain:** its shortest unbroken end in which every past owner still hands the group over. The present owner's own older hand-overs are not needed, since a device that knew them as the owner takes their statement as it is. The chain has to be unbroken, so only its beginning is ever cut. Two people who hand a group back and forth stay at one; with an earlier owner before them, theirs add up.
2. **At most six are carried,** the same for every group. Beside six, a group with 50 members, a full extension area and a title at its most has room for 30 accounts removed, 6 KiB for names, and some links.
3. **At six the owner can hand the group only to the past owner at the beginning of the chain,** if that person is in the group: they would be the owner, and their own hand-over is then cut. The owner's device refuses anyone else, before it writes anything. The owner can stay, or dissolve the group.
4. **No one is refused at a join for it.** Links give way instead. While a statement is over the most, in this order (it takes the place of G026's list):
   - links of a maker who has more than two;
   - the names of the changes folded (the change floor goes up to the statement);
   - accounts removed, until 6 KiB are free or 30 are left; in G026's order, so those removed since the statement before are the last to go;
   - links: first one of each maker's two, the one that expires first, so that nobody loses an only link to another's second; then those that expire first;
   - names of the changes that say a later statement, when those 6 KiB do not hold them.
5. **A link left out has ended,** as one its maker revoked. Its maker can make another. Up to three hand-overs all 100 links of a full group fit.
6. **A device looks before it makes a link** and says that there is no room. That is the maker's own look and no rule of the group: another app may make the link all the same. It counts, and the owner's next statement leaves out what has no room.

**Alternatives:** three, with all links kept (a fourth owner could not leave a group); a number that depends on how full the group is (then a join or a link would be refused for hand-overs nobody sees, or the devices would have to judge by bytes, which apps in use do not); the older hand-overs beside the statement, kept by the members and sent to a device that asks for them (every member's app has to know how to ask, and what a group gains is a seventh different owner).
