# Group chat — phases

<!-- Moved here from the app's repo, 2026-12-12; earlier history is there. -->

Ordering and checkboxes only, the engine's rows; the screens' rows (C4, the mention UI of m3–m5, the menus and sheets
of o1–o5) stay with the app. **Status:** [CURRENT_STATE.md](CURRENT_STATE.md). **Spec:** [DESIGN.md](DESIGN.md),
decisions [DECISIONS.md](DECISIONS.md); normative wire in [WIRE.md](../../modules/conversation/docs/WIRE.md).

```
C0 ── C1 ── C2 ── C3 ── C4 ── C5            (base group chat — landed)
                 └── R (signed roster + member check, G010–G013 — landed)
                       └── M (mentions, G015: m1 ── m2 ── m3 / m4 ── m5 ── m6)
L (size limit, G014) — independent
O (open groups, G017–G022, calls V062): o1 ── o2 ── o4 ── o5
                                         o3 (any time; needs only today's create-group path)
                                         guests (after o1 and o4)
```

## C0–C5 — Base group chat

- [x] C0 `e2e_public` auto-key send / compose enablement
- [x] C1 `route.kind=group`, N ciphertexts per message (G008)
- [x] C2 Membership events: invite / accept / decline / remove / leave / owner transfer / rename / fork
- [x] C3 Roster storage (`IGroupRosterStore`), group-scoped sync
- [x] C5 Fork with members, fresh start (G002)

## R — Signed roster and member check (G010–G013)

- [x] G010 / G011 per-pair numbering in groups
- [x] G012 owner-signed roster statement with an owner chain (`GroupRosterStatement`), re-signed after a leave, carried by roster events
- [x] G013 member check (`GroupRosterSync`, request / reply on the control lane — `MakeGroupRosterSyncFamily`), send gate while checking / removed
- [x] Groups and card floors in the local account backup; lab `group_restore_checks_members`, `group_removed_member_restores`, `group_restored_owner_takes_newer_roster`
- Restore itself is unsupported in the product (the app's at-rest A011): the member check only runs in the lab until restore returns

## L — Group size limit (G014)

- [x] Owner refuses create / invite beyond 50 active members (`kMaxGroupMembers`, `kGroupFullError`)
- [x] `group_invite_refused { group_id, invite_nonce, reason: "group_full" }` for an accept that arrives when full (`ApplyInviteAcceptToRoster` closes the invite; `GroupMembershipWorkflow::RefuseInvite`); the invitee drops its local group (`InboundMembership::ApplyInviteRefused`: removed, read-only) — only for its own invite from that sender
- [x] Wire doc ([WIRE § Group size](../../modules/conversation/docs/WIRE.md#group-size)); gtests (apply, ingest both sides, codec). No lab case: it needs 51 users

## M — Mentions (G015)

**m1 — Wire**
- [x] `ChatPayload` content type 6 `text_spans` (`modules/delivery/TextSpans.*`, `ChatPayloadCodec`): structure checks reject, a bad range drops its span, unknown kinds kept and written back; stored as `Text` with `spans` in `payload_json`
- [x] Unit tests (`modules/delivery/tests/text_spans_test.cpp`)

**m2 — Who a mention reaches; alerts**
- [x] `MessageMentionsUs` (`modules/messaging/MentionAlert.*`): our account mentioned, or everyone from the signed roster's owner; never own / blocked sender / direct chat / removed / checking group
- [x] A muted group alerts on a mention at most once a minute per group (`NoticeAlerts`, `kMutedMentionAlertGapMs`)
- [x] **Held mentions:** `MentionVerdictFor` tells a mention that cannot be decided yet (`Held`: the group is checking, or its roster unknown) from one that does not reach us; the orchestrator holds it in memory and decides it when the group's roster changes (`IGroupRosterStore::SetOnChanged` → `DecideHeldMentions`) — marked and alerted like a fresh one if under `kHeldMentionMaxAgeMs` (10 min), else dropped. gtest for the verdict; no lab case yet (a restore's check settles too fast to mention into reliably)
- [x] Alerts for group messages that arrive over Amp too: both ingest paths raise the background notice through one helper (`MeshDeliveryOrchestrator::BackgroundNoticeFor`); the alert decision is one function (`NoticeAlerts`)

**m5 — Sending**
- [x] `ConversationsFacade::SendGroupText(thread, text, spans)`: spans checked, kept in `payload_json`; a group send with spans carries the full ChatPayload (type 6) — it used to send only rich non-text content that way
- [x] Re-encode rule: quote / share build fresh plain text (no spans carried); a quoted part's spans are never highlighted or matched at send

**m6 — Proof and promotion**
- [x] Promote: the wire normative; G015 status → implemented. gtests `mention_alert_test`; lab `muted_group_alerts_on_a_mention`

## O — Open groups (G017–G023)

Accepted 2026-11-05 (Hongwei), revised the same day after review (statement plus changes instead of a general log; two presets; no bans, approval, invite count or history setting). One PR for the whole feature, at the end. Each phase: gtests for its rules, a lab case where two or more devices are needed, then promote the shipped wire and set the decision's status. Not in O: message requests (G023 item 3) — the app's privacy project. The relay's view of groups is in o2 (G018 item 7).

**o1 — Roles and presets (G017)**
- [x] `admin` role live; one permission function every check calls (`GroupAllows`, `modules/conversation/GroupPermissions.h`); the unused `GroupPermission` flags and `invite_policy` / `history_visibility` fields removed
- [x] Presets Open (default) / Managed in the owner's statement (sign bytes v2, clean cutover); receivers take roles and preset on keep and adopt; the owner sets it (`SetGroupPreset`) — it takes effect with o4, once members' invites and renames carried on the wire
- [x] `@everyone` for the owner and admins (G015 amendment): eligibility (`MentionVerdictFor`), the send-time check, the roster's everyone senders (`MentionRoster`)
- [x] Appoint / demote an admin (owner): `member_role_changed` / `group_preset_changed` with the re-signed roster, refused unless the roster bears them out
- [x] gtests (`group_permissions_test`, the statement's preset and admins, `GroupSettingIngestTest`, mention alert / roster); lab `group_owner_appoints_an_admin`

**o2 — Changes on top of the owner's statement (G018)**
- [x] **Engine, a pure library (not wired yet):** `GroupChange` (codec, device-key sign / verify against the signer's card, change id, `ChangesHash`), the statement's v3 fields and sign bytes (`added_by`, title, `removed`, `links`, `folded`; `SignStatement`), `CheckChanges` / `ComputeRoster` (R1–R6, any order the same roster) and `FoldChanges`, in `modules/conversation/GroupChange.*`, `GroupRosterRules.*`, `GroupRosterStatement.*`; encodings in [DESIGN § Open groups](DESIGN.md#open-groups-g017g023). gtests `group_change_test` (signature, tampering, cards, golden ids, statement v3) and `group_roster_rules_test` (each rule's G018 scenario, presets, links, fold-then-compute, all 40320 orders of eight changes). Still to do for the items below: wiring into the workflow, the receive pipeline, the member check
- [x] Changes signed by the device key and checked against the signer's card; the statement stays account-signed (G018 item 9); a change carries the signer's card on its first send (`SignOwnChange`), a reply carries each signer's card once
- [x] Change codec and signature; the roster from the latest statement plus changes by R1–R6 through one apply path (`group_roster_sync::ApplyView`, replacing Adopt); `group_change` (stored DM) received, kept when it proves itself or lacks its card (asked for; a card that arrives rechecks), its line once; the owner folds changes into its next statement (`OwnerDraft`: on receipt, debounced 3 s, at messaging start, before answering a check)
- [x] Statement fields: roles, preset, `added_by`, `removed`, `links`, `folded`, and the change floor (`change_floor_epoch`, lag 32; `folded` entries carry their base epoch) — sign bytes v3; the store's held changes and `added_by` (`IGroupRosterStore`)
- [x] Producers: a leave is the leaver's signed change (no `member_left`); an admin removes members (`RemoveAsAdmin`: the remaining members first, then the removed, who goes read-only); the owner's removal folds its own `remove` at once
- [x] The relay stops learning the group (G018 item 7): the group id inside each copy's ciphertext (off `route.group_id`; sign v4), the member check just after decryption, stream id `v1:g:` + hash(group id, the pair) + the sending device (no epoch: a record holds copies at several pair epochs, M022); the wire docs updated; gtests `GroupCopyPrivacyTest`, `RelayStreamKeyTest`, `ACopysPlaintextNamesItsGroup`, `AMissingGroupCopyIsAskedForInItsGroup`
- [x] `statement_epoch` and `changes_hash` in each group copy's plaintext (`group_copy_version` 2); the member check (G013) carries the statement and changes (≤ 64, ~96 KB, `more` / `after`); catch-up from a sender ahead of us, at most once per group per 30 s
- [x] gtests: each rule (`group_roster_rules_test`, with the floor), the wiring (`group_changes_wired_test`: apply path, forged / no card / card arrives, a removed signer, admin vs member removal, drafts, the fold, the floor, copy state, the limiter, replies with changes and paging), the pipeline (`GroupChangeIngestTest`: a leave replacing member_left, forged, no card, admin removal and read-only, the owner asked to fold; `GroupCopyPrivacyTest.ACopyFromASenderAheadOfUsAsksItToCatchUsUp`), the store contract (`group_roster_conformance_test`)
- [ ] Lab `admin_removes_while_owner_is_away` (the owner makes Bob admin and goes offline; Bob removes Dave; Carol leaves; the owner folds when back): written, not yet run. A member's invite while the owner is offline comes with o4

**o3 — Make a group during a call (G022)**
- [x] The offer's rule (`OffersMakeGroup`, calls' `CallScreen`: a call with no group and 3+ people); `CreateGroupFromSession` invites by account (people met in the call need not be contacts)
- [x] The invite with `context: call` and `call_id` (additive), held among that call's invites (`GroupInviteGate::InvitesInSession`); the live call stays as it is
- [x] Consent amendment (G022; the group-invite default became `everyone` on 2026-11-11): `contacts_only` lets in an invite from someone this device is in that live call with (`GroupInviteGate::InLiveSessionFn`, filled from calls' `InLiveCallWith`); blocked and `nobody` still refuse
- [x] gtests (`GroupInviteGateInSessionTest`, `GroupInviteIngestTest.AStrangersInviteFromOurLiveCallIsKeptAndShownInTheCall`, the invite codec, `InLiveCallWith`)
- [ ] Lab `call_grows_into_a_group` (a 1:1 call grows to three, one makes a group, one joins from the call, one does not and stays in the call): written, not yet run

**o4 — Members invite; removal (G019, G020)**
- [x] Invites by members per preset (`GroupAllows(Invite, …)` in `InviteIdentity`); the accept goes to the inviter, whose device checks its pending invite (`ApplyInviteAcceptToRoster` → `InviteAccepted::SignAdd`) and signs the `add` (`DraftAdd`, `GroupMembershipWorkflow::AdmitInvitee`): `group_change` to the members with the newcomer's card (`newcomer`), the join bundle to the newcomer (`member_joined` with the statement, the held changes and the cards, checked by `CheckJoin` before anything is kept, `InboundMembership::ApplyJoinBundle`); the owner's own invites keep its statement event, the newcomer's side is one path; `not_allowed` refusal; the size limit (R5) refuses the invitee
- [x] The invite carries the member count only (`member_count`, `owner_identity` on the invite); `member_joined.added_by` and the change lines
- [x] Removal by admins (members only); order (remaining members first); re-admit only by owner / admins (`readmits` from `RemovedEntry`; a member's invite of someone removed refused)
- [x] Bulk: remove everyone one member added (owner, admins: `RemovableAddedBy`, one removal each), re-invite everyone one admin removed (owner: `RemovedBy`, an ordinary invite each)
- [x] Members rename under Open (`DraftRename`, `RenameAsMember`: a `rename` change, the chat's title follows) per `GroupAllows(Rename, …)`; the owner's preset switch
- [x] gtests `group_member_invites_test` (a member's add under Open with added_by, refused under Managed, the inviter's accept checks, full, the owner's own accept, re-admit by an admin and a member's refused / void, a folded removal's re-admit, renames by preset, the bundle's changes, the newcomer checking a forged statement / change, bulk targets by role, the invite and change wire), `JoinBundleIngestTest` (a member's bundle, forged add / statement, a bundle for an invite we did not take), `LiveSessionConversationTest`, `LiveSessionGroupsTest`
- [ ] Lab (written, not yet run): `member_invites_while_owner_is_away`, `managed_group_only_admins_invite`, `admin_readmits_a_removed_member`, `remove_everyone_they_added`

**o5 — Invite links (G021)**
- [x] `link_add` / `link_revoke` (`DraftLinkAdd` per the preset, `DraftLinkRevoke` by the maker, admins, owner); links die with their maker's membership (`ended_links`, a void `link_add` of a maker who left included); a link's `uses` signed into the statement; the link format (`pp://join/…`, `GroupInviteLink`), the secret's hash, the secret kept encrypted (`IGroupInviteLinkStore`)
- [x] Join request → preview → confirm on the control lane (family `group join`); `JudgeJoin`'s refusals (`expired` / `revoked` / `used_up` / `removed` / `group_full` / `rate`), each only after the secret matched — an unknown link or a wrong secret gets no reply (dropped, counted, logged once a minute); 20 requests an hour per link; the confirm's `add` with `link_id` (`AdmitByLink`, shared with `AdmitInvitee`), the join bundle taken from the answerer of a confirmed join (`JoinRecord`); `member_joined.by_link`
- [x] gtests `group_invite_links_test` (the link's text and malformed ones, the hash, the wire, each refusal, the rate, the uses, a link dying with its maker, the drafts, the join record), `group_roster_rules_test` (ended links, uses and the fold), `LinkJoinBundleIngestTest`
- [ ] Lab (written, not yet run): `join_by_link` (a member's link, a stranger with no contacts joins, the full roster, the use counted), `refused_links` (revoked by the owner, expired, a maker who left; a wrong secret gets no answer)

**Guests in a group's call ([calls V062](https://github.com/people-post/pp-cpp-realtime/blob/main/projects/p2p-av-calls/DECISIONS.md#v062--guests-in-a-groups-call-labelled-brought-by-members-removed-by-owner-and-admins))** — after o1 and o4
- [x] `guest` / `brought_by` on the mid-call invite in a group's call
- [x] Only members allowed to invite bring guests; each participant's device checks
- [x] `call_remove` for guests from the owner / admins; key rotates without them; their device leaves
- [x] A guest added to the group by whoever may invite under the preset since o4 (`GroupAllows(Invite, …)`)
- [x] [CALLS.md](https://github.com/people-post/pp-cpp-realtime/blob/main/docs/architecture/CALLS.md) updated when it ships
- [ ] Lab `group_call_guest` run (registered; Bob brings Erin, a member's remove refused, the owner's rotates the key, no rejoin by herself)
