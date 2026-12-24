# Group chat — current state

<!-- Moved here from the app's repo, 2026-12-12; earlier history is there. -->

**Last updated:** 2026-12-12 (moved here; the engine's rows only — the screens' state is the app's). Before the move:
2026-11-05 (o5 on `feat/group-invite-links`: invite links — a member makes one per the preset (`link_add`, the secret
kept encrypted), Revoke by its maker, admins and the owner; the maker's device answers a stranger's request with a
preview (name, member count) or a refusal, and on the confirm signs the `add` with the link's id and hands the join
bundle; links die with their maker; 20 requests an hour per link; two lab cases written, not yet run). Before that: o4
(members invite per the preset, the inviter's device signs the `add` and hands the newcomer a join bundle it checks
itself; the invite's member count; `added_by`; re-admit by owner / admins; the bulk remedies; members' renames; the
preset switch; guests added to the group by whoever may invite; four lab cases written, not yet run); o2 (changes on
top of the owner's statement — `group_change`, one apply path, the owner's fold, the change floor, copy state and
catch-up; leave and admin removal as signed changes); open groups G017–G023 accepted and revised after review
([PHASES § O](PHASES.md#o--open-groups-g017g023)); G016 dissolve (2026-10-31); G015 mentions (m1–m6) and the signed
roster + member check G012 / G013 (2026-10-30).

Ordering and checkboxes: [PHASES.md](PHASES.md). Read [DECISIONS.md](DECISIONS.md) G012–G015 before touching rosters
or mentions. Code: `modules/conversation/` (and `conversation/hub/`); [module docs](../../modules/conversation/docs/README.md).

## Landed

| Area | State |
|------|-------|
| Base group chat (C0–C5) | Create / invite / accept / remove / leave / transfer / rename / fork; N ciphertexts per message; roster behind `IGroupRosterStore` |
| Per-pair numbering (G010 / G011) | Implemented |
| Owner-signed roster (G012) | `modules/conversation/GroupRosterStatement.*`; roster events carry the statement, `owner_transferred` the signed hand-over; re-signed after `member_left`; since o2 (G018) a leave is the leaver's signed change and every statement the owner signs folds the changes it holds |
| Member check (G013) | `modules/conversation/GroupRosterSync.*`; request / reply on the control lane (`GroupRosterSyncFamily`); sends refused while checking / removed |
| Groups in the account locker | Groups ride in the encrypted account locker (the app's multi-device M023): a restore from the recovery phrase brings them back checking their members (G013); a group left is kept as a tombstone |
| Size limit (G014) | 50 active members; the owner refuses create / invite past it and refuses a late accept (`group_invite_refused`); the invitee's group goes read-only |
| Dissolve (G016) | The owner dissolves a group for everyone: `group_dissolved` (owner-signed roster statement with `dissolved`) to each member. Ending is one transaction with the sends still owed (`IGroupRosterStore::EndGroup`), resumed at start and after failures (`GroupMembershipWorkflow::ResumePendingGroupSends`). Receivers judge it like any owner statement (`ApplyDissolvedStatement`: owner, epoch, `OwnerHandedOn`), empty the roster and mark the group `dissolved`; the chat stays read-only; sends, invites, traffic, checks refused or dropped; a dissolved group answers checks with the dissolve; outstanding invitees get `group_invite_refused` (`group_dissolved`); the owner's other devices hear on the control lane and from the locker's terminal tombstone; group calls cannot start or ring and a live one ends. Not unit-tested: the owner's workflow (`DissolveGroup`, the pending-sends build, retry timers) — no harness for `GroupMembershipWorkflow` |
| The group's picture and slots (G024, G025) | Wire entries `0x0008` and `0x0200`–`0x020b`, R7 (`GroupRosterRules`), the owner's fold, `DraftPicture`; the bytes (`hub/GroupAssets`) over HTTPS and Amp stores; the facade's `SetGroupPicture`, `ClearGroupPicture`, `GroupPicture`. The app's part: the store (`IGroupAssetStore`) and the screen. No slot has a use yet; pinned messages and files are the first planned. Not run in the lab |
| Mentions (G015, m1–m6) | Wire `text_spans` (type 6, `modules/delivery/TextSpans.*`); `SendGroupText`; who a mention reaches (`MentionVerdictFor`, held while a group checks, decided on settle); alerts through a mute once a minute unless mentions are muted too (`NoticeAlerts`); both ingest paths notice. Lab `muted_group_alerts_on_a_mention` |

## Open (next first)

1. **Open groups (G017–G022, calls V062)** — accepted and revised 2026-11-05. **o1 built** (roles, the preset in the
   owner's statement, `@everyone` for admins, appoint / demote; lab `group_owner_appoints_an_admin` passes). **o2 built
   and wired**: the engine, the store's held changes, one apply path (`group_roster_sync::ApplyView`), `group_change`,
   leave and an admin's removal as signed changes, the owner's fold, the change floor (lag 32), copy state and
   catch-up, the group id off the relay (G018 item 7; sign v4); lab `admin_removes_while_owner_is_away` to run.
   **o3 built**: invites by account with `context: call`, the G022 consent amendment; lab `call_grows_into_a_group`
   passes. **Guests in a group's call (V062) built**: brought per preset, removed by the owner and admins, added to the
   group by whoever may invite (since o4); lab `group_call_guest` passes. **o4 built**: invites per the preset, the
   accept to the inviter whose device signs the `add` (G018) and sends the join bundle (`member_joined` with the
   owner's statement, the changes, the cards — the newcomer checks it before keeping anything), `member_count` on the
   invite, `added_by`, re-admit, the bulk remedies, members' renames as `rename` changes, the preset switch; labs
   `member_invites_while_owner_is_away`, `managed_group_only_admins_invite`, `admin_readmits_a_removed_member`,
   `remove_everyone_they_added` written, not yet run. **o5 built**: invite links (G021 *As wired (o5)*: the request
   goes to the maker only; the preview names the group and its owner; uses in the statement); labs `join_by_link`,
   `refused_links` written, not yet run. Changes are signed by the device key, the owner's statement by the account
   key (G018 item 9). Message requests (G023) belong to the app's privacy project.
   [PHASES § O](PHASES.md#o--open-groups-g017g023).
2. A lab case for a held mention.

## Notes for whoever picks this up

- The mention-alert rule reads the roster on arrival; whatever shows a mention must re-check at display (a late roster
  restores highlights).
- `@everyone` eligibility is the owner in `group_metadata.owner_identity`, which follows the signed roster (G012) — do
  not trust a role field from the message; the engine checks `metadata.owner_identity`.
- Lab group scenarios run in the app's lab (the real stack, no screens).
