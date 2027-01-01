# conversation — capability docs

The audience layer messaging and calls share (its own since move 3, in steps 3a–3e): the conversation a message or a
call belongs to, its timeline, its members, its keys and who may enter it. Step 3a brought the thread model and its
store ports: the thread (`Thread`, `ThreadKind`), the catalog (`IThreadCatalog`: a direct thread per communicating
identity and channel, a group's thread), the transcript (`IThreadTranscript`: the rows, their pages and context, removed
ids), the thread's memory (`IThreadMemory`, `ConversationSummary`), its sync (`IThreadSync`: the peer's numbering and
receive state, the epoch moves, the durable outbox) and the full seam (`IThreadStore`); Thread's JSON (`ThreadJson`) and
the integrity check on the sync state (`E2eIntegrityUtil`). The app's storage implements the ports in SQLite; the
conversation keeps a store in memory for tests (`InMemoryConversationStore`: the threads and the peer sessions over
shared rows, as SQLite's `chat_targets` keeps a direct thread and its account-level session on one row).

Which messages of ours a recipient's device is still owed is kept through `IOwedCopyStore` (ids alone, bounded; messaging
sends them). An app's store runs `testing/OwedCopyConformance.h`; without one they are in memory (`OwedCopyMemory`).

Step 3b brought the groups' membership, from messaging. Its lib (`lib/conversation`, `pp_lib_conversation`): the
group's model and its store ports (`GroupTypes`; `IGroupRosterStore`, `IGroupInviteLinkStore`, which the app's SQLite
stores implement), the owner-signed roster (`GroupRosterStatement`) and the changes members sign on it (`GroupChange`,
the roster they make, `GroupRosterRules`), the member check and catch-up (`GroupRosterSync`, `GroupRosterSyncCodec`,
`GroupRosterSyncFamily` on the control lane; `GroupCopyState`, what a group copy says of its sender's roster), roles
and presets (`GroupPermissions`), invites (`GroupInviteGate`, the inviter's standing from people's
contacts by `GroupInviteStanding`), invite links and joins by link (`GroupInviteLink`, `GroupLinkJoin`,
`GroupLinkJoinFamily`), the membership controls (`GroupMembershipCodec`, `GroupMembershipApply`) and the lines a
group's chat stores for them (`GroupChangeLines`; how a transcript words them is the app's), the groups we are in
(`LiveGroups`), the roster's version the composer's `@` list follows (`GroupRosterVersion`); and a peer's direct thread
(`PeerThreadLogic`). Its workflows (`feature/conversation`, `pp_feature_conversation`): a group's membership
(`GroupMembershipWorkflow`: making a group, during a call too, invites and their answers, removals and
leaves, the statement, roles and the preset, dissolving, the member check, the locker's groups), invite links
(`GroupInviteLinkWorkflow`), a batch of invites (`GroupInviteBatch`) and the bytes of a group's picture
(`GroupAssets`, over the app's `IGroupAssetStore`: put, held and fetched at relays' stores). What they send goes to messaging through
`IGroupMembershipMessaging` — a direct message, the control lane, our own devices, our cards, the inbox's notice of a
group ended elsewhere — which the conversations hub fills over its delivery orchestrator; the hub owns them. Its group
stores in memory (`InMemoryGroupStores`: rosters and invite links) are for tests. Messaging keeps a group's chat: the
pairwise copies (`GroupE2ePayloadCodec`) and mentions; the receive pipeline's membership step came in 3d.

Step 3c brought the thread-bound key state and admission. The keys (`lib/conversation`), on delivery's pairwise
sessions: a private chat's PSK generated, imported, verified, rotated and its bundle exported
(`PskSessionCoordinator`, from delivery), a public 1:1 chat's device lock and auto-rekey (`PublicPskLockCoordinator`,
from delivery), the epoch-only bump of Start new secure chat — the other side follows on the first message it reads at
the new epoch (`ThreadReceivePipeline`) — and the compromised chat's pause (`EpochBumpCoordinator`, from messaging). They work on the thread's key state through
`IThreadKeyState` (`common/thread`): the session the thread is under (`GetThreadChatTarget`, `ThreadChatTarget`) and
its epoch moved with the key (`CancelOldEpochPending`, `AdoptChatTargetEpoch`, `BumpLocalChatTargetEpoch`), over
delivery's `IChatTargets`; `IThreadSync` extends it and the app's thread store fills it, the keys themselves staying in
`chat_targets` through delivery's `IPeerSessionStore`. Admission (`feature/conversation`): who gets a
relay grant (`RelayGrantPeers`: contacts not blocked and the members of our groups; the grants
themselves are delivery's `RelayGrantCoordinator`, which the hub feeds from it) and a 1:1 chat held while its
recipient has not added us (`StrangerHold`). The invite policy's gate came in 3b (`GroupInviteGate`); the
preferences the hub projects (`HubPolicyPrefs`: attachment downloads, live-session invites, the group invite policy)
stay messaging's with their users. Messaging's delivery orchestrator keeps the key actions as forwards onto these
(sending is messaging's), and the receive's thread steps apply an inbound rotate through `PublicPskLockCoordinator`
(3d).
Initiation pricing is pricing's and the payment promise pp-cpp-core's (`core/payment`), both below the conversation.

Step 3d splits the receive pipeline. Its first part brought the ingest classifier (`E2eIngestClassifier`, from
delivery): a received message's place in its thread's numbering — duplicate, bootstrap, contiguous,
gap, late fill, backfill, a new epoch, or a compromise in a private chat — and the thread's sync state after it, over
pp-cpp-crypto's `ReplayWindow`. Messaging's `RelayReceivePipeline` calls it, and the app's storage tests run it over
SQLite. Then, once the sender check had gone down to delivery (`InboundSender`), the membership step
(`InboundMembership`, from messaging's receive pipeline): a received membership control — an invite and its answers,
a join bundle, a signed change, the owner's statement, a transfer, a removal, a rename, a
role or preset, a dissolve — applied to the group's roster and its chat's lines, over the thread store,
the rosters, the sender check's kept cards and card hooks (a change's signer) and the invite gate; what it leaves the
caller to show and send (`MembershipOutcome`, which the pipeline's outcome extends); a group copy's roster state (the
catch-up) and the groups a copy's sender shares with us. The pipeline owns one and calls it
on the direct and group paths, out of order too. What the hub then has the membership workflow send
(`FollowUpMembershipAfterIngest`, `feature/conversation`) moved with it. Then the timeline step
(`ThreadTimelineIngest`, from messaging's receive pipeline): a chat copy's place in its thread's numbering — the sync
state of its sender's numbering loaded (a direct copy's by the pair's epoch, device pairs apart; a group
copy's from scratch when none is held), the classifier run over the replay window it keeps per thread, pair epoch and
sending device, and one commit: the message stored with the state it leaves (the thread adopting a new epoch), a refused
message's seq consumed, a private chat latched compromised, a newer app's seq closed; with the tail's rule
(`thread_timeline::AdvanceContiguous`, from messaging's chat sync, which calls it). Last,
the direct and group bodies (`ThreadReceivePipeline`, from messaging's receive pipeline, which now routes copies to it
and keeps the control lane, a sibling's sent copies and a newer app's envelopes): a chat copy taken into its thread —
the thread found (a public 1:1 chat opened for it), a blocked sender dropped, its signature checked (delivery's
`InboundSender`), the copy read under the pair's session, an inbound rotate checked and applied
(`PublicPskLockCoordinator`), the timeline step in the copy's turn, the membership step and a bound family's apply, a
membership control applied out of order when the stream drops it — and the row stored with what the app does on each
side of its append (`IInboundRowSteps`, `common/thread`: messaging's withdrawals, edits and reaction cap, run inside
the turn); a group copy is opened through `IGroupCopyReader` (messaging's group codec). What it sets is
`ThreadReceiveOutcome` (over `MembershipOutcome`; the pipeline's outcome extends it). It owns the membership and
timeline steps; messaging's pipeline owns one, with the ports' implementations.

Step 3e, the last of move 3, brought calls' thread resolution (a live session resolves its conversation here, no wire
change) and peer-direct blob authorization. Its first part, a live session's conversation reads
(`LiveSessionConversation`, `lib/conversation`): the thread it lands in on this device (`ResolveSessionThread`: a
group's thread, where its messages are filed — the catalog's `FindGroupThread`, the group's target first — none when
this device has none, never the pair's DM; else the pair's DM, the private one when there is one, else the public one,
made when missing and titled by people's contact), who is in a group now (`GroupMembersNow`) and an account's standing
in the group's session (`GroupStandingOf`, `SessionGroupStanding`: member, may bring a guest, may remove one, may invite
to the group, by `GroupAllows`), with the dissolved group's rule (nobody is in it) written once. Then the port calls
take them through (`ILiveSessionConversation`, `common/thread`: `ThreadFor`, `GroupMembers`, `StandingIn`, with the
neutral `SessionGroupStanding`), its implementation (`LiveSessionConversation`, over the catalog, people's contacts and
the roster store read where it is at each question, so a live session may outlive the membership workflow) and a fake
for tests (`FakeLiveSessionConversation`: the pair's thread is "dm:" + the peer). The app builds the implementation over
the profile's stores and hands it to calls, which map the standing into their own words. Last, a peer-direct (Amp)
request's chat (`PeerDirectRequestChat`, from messaging's blob serving): a chat-blob request for us, verified as signed
by its requester for the link it came on (delivery's `PeerRequestAuth`), asks in our direct thread with the signer on
its channel, end-to-end only — never the thread id it names, which is the requester's own — (`AuthorizeBlobRequest`,
`RequesterDirectThread`, which messaging's history responder uses too), and only an attachment this device sent there is
ever served (`SentAttachmentInThread`). Serving stays messaging's: the pending cache, the cipher, the receiver's push
gate, and history sync itself.

The chat-storage decisions it carries: a direct thread per communicating identity and channel, thread ids local
to each device, the wire routing by the peer's session, the chat tiers (the tier itself, `ThreadChannel`, is a wire
value and delivery's), and the durable outbox kept from the thread store.

**A node relay in the 1:1 chat** (`NodeRelayChat`, since v0.46.0; [contracts/NODE_INVITE.md](../../../docs/contracts/NODE_INVITE.md)): an invite's opening sent into the chat with the other account (the one its live sessions use), this device's marks on its line (joined, not now, ended; since v0.47.0), and the invitee's Local pay lines written from a pay or offers read, by their deterministic ids, only when new.

**Order and times** (pp-specs
[programs/outside-time](https://github.com/people-post/pp-specs/blob/main/programs/outside-time/README.md), § 5). A
message has two times: `timestamp`, its writer's, and `received_at`, when this device got it, by our own clock.

- **The chat list** goes by when this device got each chat's last message (`MessageGotMs`). What one read of an inbox
  from its start brings has one time, that read's start, and those chats go by when their last message was sent
  (`Thread::last_sent_at`): below whatever comes after the read. A chat never moves back.
- **A message shows** its writer's time, never later than when this device got it (`MessageShownMs`).
- **Inside a chat** a message is the newest row, unless its numbering has a later one stored that its sender did not
  write before it, and that one and all after it came within ten minutes of this one, by our clock: then it fills a
  gap, and goes to its number's place (`InsertMessageBefore`). So no sender has a place among messages of another day; a
  message that comes later than that is new, and shows when it was sent. Older history this device asks for goes to its
  place however long ago the rest came.
- **What fills a gap is not news.** That is about the order and "recent": the chat keeps its preview, its time and its
  place in the list. It is still a message the person has not seen: it is counted unread, and they are told of it.
- **A summary** that covers the place a message goes to is forgotten: it never had its words.
- **Mentions** go by when their message came, then by when it was sent (`IThreadMentionsStore`).

`received_at` stays on this device. Rows kept from before it have none and go by `timestamp`, held to now. A store runs
`testing/ThreadTimesConformance.h` (and messaging's `testing/ThreadMentionsConformance.h`).

**Paths** (`modules/conversation/`, included as `"conversation/…"`, namespace `pp::conversation`; cpp-source-layout CS006): [`conversation/`](../) — the thread logic, membership, keys and the receive pipeline's steps; [`types/`](../types/) — the thread model and its store ports; [`hub/`](../hub/) — the membership workflows, relay grants' peers and the stranger hold.
Its targets are in [`CMakeLists.txt`](../CMakeLists.txt); its tests carry the CTest label `capability:conversation`.

**Below it:** delivery, pricing, content, net, people and the base. Delivery keeps what it carries and puts on the wire
— the message row (`ThreadMessage`, its delivery state and transport), a direct chat's target (`DirectChatTarget`), the
tiers, the peer-direct history and blob requests, the receive watermarks (`common/chat/`) — and keeps the pairwise
sessions, device pairs included (the control lane uses them). It reaches the threads
through two narrow ports of its own that the conversation's ports extend: `IMessageRows` (a send's row, its outcome's
mark, the reaction cap; `IThreadTranscript` extends it) and `IChatTargets` (a send's numbering: the sender seq and
the session epoch; `IThreadKeyState` extends it). Messaging and calls build on it (broadcast through calls); it uses no messaging, calls or
account.

**Not here:** history sync and peer-direct blob serving stay messaging's, and so do the receive's
routing, its control lane and a newer app's envelopes (messaging's `RelayReceivePipeline`).

## Docs about it

- [WIRE.md](WIRE.md): the group chat's wire inside the ciphertext — the group copy's plaintext, the membership
  controls, the owner-signed roster and the changes on it, the roster check, `text_spans`
- Design and decisions: the [group chat project](../../../projects/group-chat/README.md) (G001–G023)
- Vectors: pp-specs `vectors/group_roster_vectors.json` (at the tag `cmake/PpPins.cmake` pins; [pp-specs](https://github.com/people-post/pp-specs/blob/main/vectors/README.md))

This folder holds the capability's own docs: documentation lives with what it describes.
