# Message categories

**Tier:** architecture

Every system message kind (a System row's `control_type`) is declared once, in `delivery/types/MessageKinds.cpp`, by
what it is. How it travels and for how long is derived from that declaration, not chosen per feature. The decisions are
[projects/message-categories DECISIONS](../../projects/message-categories/DECISIONS.md) (MK001–MK008; MK006 and MK008
withdrawn); the first kind built on them end to end is the node relay invite
([contracts/NODE_INVITE.md](../contracts/NODE_INVITE.md)).

## Categories

| Category | What it guarantees | Carrier | A line? |
|----------|--------------------|---------|---------|
| **Signal** | Fresh or lost: live signaling (a call's). Nobody waits for a lost one. | lane | never |
| **Ask** | A machine question with a machine answer (a card, a copy, a file), and the answer. | lane | never |
| **Fact** | Arrives or expires at its lifetime; applied once, or again to the same effect. | stream if it has a line (or released apps read it there), else lane | its declaration's |
| **Local line** | Never sent: a line a device writes into a chat from what it knows. | none | always |

## What a kind declares

- **category**, **audience** (a contact, our own devices, or both), **lifetime**, **sender rule** (`MessageSender`:
  own account, contact, peer, group member, call participant, any account, no one), **line** (none, quiet, news, by
  message), **released** (an app already out reads it: its wire bytes are fixed);
- a stream kind with a line: a **fallback text** an older app shows, which names neither the reader nor the sender —
  every one, released or not, but the eight released before MK009 (a closed list);
- a Fact something can become of later: its **stale rule**, how a device that missed it learns it — stale-safe, the
  only one built (it learns where it acts: the service refuses);
- a lane kind that lives longer than the seen store keeps ids (3 h): **applies twice alike**;
- a Local line: its **scope** (account: derivable on every device; device: only the device that saw it).

## What is derived

| Derived | From | Where |
|---------|------|-------|
| The carrier | category, line, released | `CarrierOf` |
| The relay's `ttl_s` | the smallest fixed tier (120 s, 61 min, 7 d) not shorter than the lifetime; the full window (0) beyond | `RelayTtlSecondsOf`; `ControlLane` |
| The age it is taken at | the lifetime | `AcceptedAgeMsOf`; a family's `lane_max_age_ms` and `week_lane` (`DeclareKinds`) |
| How long its sender tries | the lifetime; past the prompt 2 min, backing off to 5 min | `RetryWindowMsOf`; `ControlRetryAfter`, `OutboxSendStillWanted` |
| How long its id is remembered | the lifetime, at most the seen store's | `SeenRetentionMsOf` |
| Whether it is in a chat's timeline | category, carrier, line, the chat | `InTimeline`, `HiddenInDirectThread` |
| Whether it is news, or quiet | line | `QuietByKind`, `IsNewsInDirectThread` |
| Whether it may wake | line (none or quiet: never) | `MayWakeByKind`; `RaisesWakePush` |
| Who may send it | sender rule; our own account too when the audience is both | `SystemControlRegistry::Admit` (own account, contact, peer); the family for the rest |
| A Local line's id | its type and its subject | `LocalLineId` |

The predicate replaced the per-feature lists: the transcript's and the inbox preview's membership and roster checks,
the inbox chrome's hidden rule, the wake rule for system rows, each lane family's age constant and the lane's tier
table. Left beside it: a hidden AI news generation (not a control kind), the call summary's own quiet test (by
message), a store's catalog checks of `send_failure` and `stranger_held`, and a test store's port.

## Fact rules

1. *Withdrawn (v0.47.0).* A state Fact with one versioned field per author: what became of a node invite is now the
   relay's to hold (pp-specs NODE_RELAY_RECORDS.md § Membership), and no other kind needed it.
2. A Fact rides the stream when it is a line, and is then held, retried and resent after a restart as any message of
   ours (`StoredFactResendAllowed`), for its lifetime; it is mirrored to our other devices as a sent copy. A Fact with no
   line rides the lane, per device; to our own devices too.
3. *Withdrawn (v0.47.0).* A lane Fact's hand-over mark, kept across a restart to send a state once more: its only
   use, a node invite's later states, went with them. A lane Fact is tried for its kind's lifetime while the app runs.
4. A Fact is never held as a stranger's message and never charged.
5. The receiver refuses a sender its rule does not allow. It fails closed: a rule whose port is not bound
   (`SenderRulePorts`, set by the composition) refuses every sender.
6. A Fact with no line never wakes.
7. A Fact's line is in its own direct chat; anywhere else (a group's chat) what shows is a Local line its receiver wrote.

## Local lines

A Local line is derived from what a device reads, and its id from its fact (`LocalLineId(type, subject)`), so a
device writes it only when it finds a fact the chat does not hold, and two devices that read the same answers write the
same lines. Account-scoped lines are derivable on every device of the account; device-scoped ones (a send or receive
failure, a chat held for a stranger, a group's owner unreachable, a group forked) are only the device's own.

A line stores data, not a sentence: the app words it (pp-specs cpp-source-layout CS026, draft). The node relay's
rows are the first (since v0.47.0): `ReadNodeRelayLine` (`delivery/types/NodeRelayLines.h`) reads them, and they carry
no text keys.

## Older apps

A Fact with no line rides the lane. An app that doesn't know a lane kind drops it unseen (no family of its own owns
it), so a no-line kind needs nothing more. A kind with a line carries a fallback text, the line an older app shows; it
never changes there. There is no per-device gate.

A system kind an app does not know shows by its fallback text. With none (empty or white space) it is no line: not
counted, previewed, notified or woken for, and on receipt it is dropped unseen, its seq closed as empty as a refused
message's (MK009; `UnknownKindWithoutFallback`). So a stream kind with a line keeps its fallback for as long as it is
declared, released or not; only the eight released before MK009 have none, and every app that hides an unknown kind
declares them.

## The kinds

69 kinds: 20 Signals, 11 Asks, 29 Facts, 9 Local lines. Lifetime "—": never sent. The registry test
(`message_kinds_test`) fails on a kind with no category, derived values that disagree, a stream kind with a line and no
fallback text outside the closed list of eight, a new no-line Fact off the lane, a fallback that names someone, or a kind declared under a retired name; each
module's kinds test fails on a control type its families own that is not declared.

A control type's name is never reused. A type no longer declared stays listed as retired (`RetiredControlTypes`):
apps out there may still send or drop it by its old meaning. Retired: `relay_invite`, `relay_invite_ack` and
`relay_invite_end`, the control-lane invite to a node relay that `node_invite` replaced.

| Kind | Owner | Category | Audience | Sender | Lifetime | Line | Carrier |
|------|-------|----------|----------|--------|----------|------|---------|
| `group_invite` | group membership | Fact | Contact | AnyAccount | 90 d | news | stream |
| `group_invite_accept` | group membership | Fact | Contact | AnyAccount | 90 d | none | stream |
| `group_invite_decline` | group membership | Fact | Contact | AnyAccount | 90 d | none | stream |
| `group_invite_refused` | group membership | Fact | Contact | GroupMember | 90 d | none | stream |
| `member_joined` | group membership | Fact | Contact | GroupMember | 90 d | none | stream |
| `member_left` | group membership | Fact | Contact | GroupMember | 90 d | none | stream |
| `member_removed` | group membership | Fact | Contact | GroupMember | 90 d | none | stream |
| `member_role_changed` | group membership | Fact | Contact | GroupMember | 90 d | none | stream |
| `owner_transferred` | group membership | Fact | Contact | GroupMember | 90 d | none | stream |
| `group_renamed` | group membership | Fact | Contact | GroupMember | 90 d | none | stream |
| `group_preset_changed` | group membership | Fact | Contact | GroupMember | 90 d | none | stream |
| `group_roster_statement` | group membership | Fact | Contact | GroupMember | 90 d | none | stream |
| `group_change` | group membership | Fact | Contact | GroupMember | 90 d | none | stream |
| `group_dissolved` | group membership | Fact | Contact | GroupMember | 90 d | none | stream |
| `group_roster_request` | group roster | Ask | Contact | GroupMember | 5 min | none | lane |
| `group_roster_reply` | group roster | Ask | Contact | GroupMember | 5 min | none | lane |
| `group_dissolved_sibling` | group roster | Fact | OwnDevices | OwnAccount | 5 min | none | lane |
| `group_owner_unreachable` | group membership | LocalLine | OwnDevices | NoOne | — | news | none |
| `group_forked` | group membership | LocalLine | OwnDevices | NoOne | — | quiet | none |
| `group_changes_lost` | group membership | LocalLine | OwnDevices | NoOne | — | quiet | none |
| `group_join_request` | group join | Ask | Contact | AnyAccount | 10 min | none | lane |
| `group_join_preview` | group join | Ask | Contact | AnyAccount | 10 min | none | lane |
| `group_join_refused` | group join | Ask | Contact | AnyAccount | 10 min | none | lane |
| `group_join_confirm` | group join | Ask | Contact | AnyAccount | 10 min | none | lane |
| `call_invite` | call | Signal | Contact | CallParticipant | 2 min | none | lane |
| `call_accept` | call | Signal | Contact | CallParticipant | 2 min | none | lane |
| `call_decline` | call | Signal | Contact | CallParticipant | 2 min | none | lane |
| `call_leave` | call | Signal | Contact | CallParticipant | 2 min | none | lane |
| `call_roster` | call | Signal | Contact | CallParticipant | 2 min | none | lane |
| `call_media_key` | call | Signal | Contact | CallParticipant | 2 min | none | lane |
| `call_ended` | call | Signal | Contact | CallParticipant | 2 min | none | lane |
| `call_sfu_attach` | call | Signal | Contact | CallParticipant | 2 min | none | lane |
| `call_sfu_attach_failed` | call | Signal | Contact | CallParticipant | 2 min | none | lane |
| `call_hop_refuse` | call | Signal | Contact | CallParticipant | 2 min | none | lane |
| `call_video_refresh` | call | Signal | Contact | CallParticipant | 2 min | none | lane |
| `call_circuit_r1` | call | Signal | Contact | CallParticipant | 2 min | none | lane |
| `call_punch_offer` | call | Signal | Contact | CallParticipant | 2 min | none | lane |
| `call_punch_answer` | call | Signal | Contact | CallParticipant | 2 min | none | lane |
| `call_join_request` | call | Signal | Contact | CallParticipant | 2 min | none | lane |
| `call_answered_elsewhere` | call | Signal | OwnDevices | OwnAccount | 2 min | none | lane |
| `call_caps_update` | call | Signal | Contact | CallParticipant | 2 min | none | lane |
| `call_connect_give_up` | call | Signal | Contact | CallParticipant | 2 min | none | lane |
| `call_remove` | call | Signal | Contact | CallParticipant | 2 min | none | lane |
| `call_group_relay` | call | Signal | Contact | CallParticipant | 2 min | none | lane |
| `call_summary` | call | Fact | Contact | CallParticipant | 90 d | by message | stream |
| `initiation_offer` | billing | Fact | Contact | AnyAccount | 90 d | news | stream |
| `initiation_accept` | billing | Fact | Contact | AnyAccount | 90 d | news | stream |
| `charge_required` | billing | Fact | Contact | AnyAccount | 90 d | news | stream |
| `promise_offer` | payment promise | Fact | Contact | AnyAccount | 90 d | news | stream |
| `promise_accept` | payment promise | Fact | Contact | AnyAccount | 90 d | news | stream |
| `promise_outcome` | payment promise | Fact | Contact | AnyAccount | 90 d | news | stream |
| `card_ask` | card_ask | Ask | Contact | AnyAccount | 1 h | none | lane |
| `copy_ask` | copy_ask | Ask | Contact | AnyAccount | 1 h | none | lane |
| `sent_copy` | sent copy | Fact | OwnDevices | OwnAccount | 90 d | none | lane |
| `file_ask` | file_ask | Ask | Contact | AnyAccount | 7 d | none | lane |
| `file_offer` | file_offer | Ask | Both | AnyAccount | 7 d | none | lane |
| `receive_failure` | receive | LocalLine | OwnDevices | NoOne | — | news | none |
| `device_list` | account cards | Fact | OwnDevices | OwnAccount | 7 d | none | lane |
| `device_features` | device_features | Fact | OwnDevices | OwnAccount | 7 d | none | lane |
| `relay_grant` | relay_grant | Fact | Contact | AnyAccount | 1 h | none | lane |
| `relay_grant_ack` | relay_grant | Fact | Contact | AnyAccount | 1 h | none | lane |
| `relay_grant_ask` | relay_grant | Ask | Contact | AnyAccount | 1 h | none | lane |
| `psk_rotate` | public chat keys | Fact | Contact | AnyAccount | 90 d | none | stream |
| `send_failure` | delivery | LocalLine | OwnDevices | NoOne | — | quiet | none |
| `stranger_held` | delivery | LocalLine | OwnDevices | NoOne | — | quiet | none |
| `node_invite` | node_invite | Fact | Contact | Contact | 90 d | news | stream |
| `relay_pay_card` | node_invite | LocalLine | OwnDevices | NoOne | — | news | none |
| `relay_pay_seen` | node_invite | LocalLine | OwnDevices | NoOne | — | quiet | none |
| `relay_pay_ending` | node_invite | LocalLine | OwnDevices | NoOne | — | news | none |
| `relay_node_stops` | node_invite | LocalLine | OwnDevices | NoOne | — | news | none |
