# Ownership and lifetime

**Tier:** architecture

The rules for who may destroy what are one convention across the C++ repositories:
[pp-specs cpp-source-layout § 12 "Ownership and lifetime"](https://github.com/people-post/pp-specs/blob/main/programs/cpp-source-layout/README.md#12-ownership-and-lifetime)
(CS024). This page holds what § 12 leaves to each repository: the list under its rule 7, and the owners here that
look like they belong on it but keep to rules 1–5 instead.

A new owner that posts work capturing its raw `this` through `pp::Lifetime` enters the first table in the pull
request that adds the capture.

## Owners that capture raw self through `pp::Lifetime` (rule 7)

| Owner | Ticket | What it posts or binds | Cancelled by |
|-------|--------|------------------------|--------------|
| `delivery::ControlLane` | `lifetime_` | each copy of `SendToMany` on its own worker (`Send` on `this`) | the destructor, `InvalidateAndWait` |
| `delivery::DeliveryOutbox` | `lifetime_` | a send's retries on a worker; the direct-send timeout and the backoff timers on the coordinator | the destructor, `InvalidateAndWait` |
| `delivery::RelayInboxCoordinator` | `lifetime_` | a poll's cursor steps; the batch's ingest and the ack on their ports' queues | the destructor, `InvalidateAndWait` (before the members those steps read go) |
| `delivery::LinkStatus` (`hub/`) | `grace_lifetime_` | the Unknown grace timer (`OnGraceElapsed`) | `Stop`, `InvalidateAndWait` |
| `messaging::MentionCandidatePreload` (`GroupMentions.h`) | `lifetime_` | a thread's mention lines, loaded off the UI thread (`Loaded`) | `Drop`, `Invalidate`: a load after it is ignored |
| `messaging::ConversationsHub` (`hub/`) | `attachment_network_lifetime_` | the attachment network's 15 s retry and its UI feed (`FeedAttachmentNetwork`) | `Shutdown`, `InvalidateAndWait` |
| | `storage_callbacks_lifetime_` | the attachment workflow's change reports and the preview hook, then their UI posts | `Shutdown`, `InvalidateAndWait`; rewired at `Initialize` |
| | `groups_lifetime_` | not queued: `WithGroups` runs its step under a bound call, so `CloseGroups` waits for a step that saw the groups open | `CloseGroups`, `InvalidateAndWait` |
| `messaging::MeshDeliveryOrchestrator` (`hub/`) | `copies_lifetime_` | the copy-accepted hook (`CopyAcceptedHook`) and the "messages changed" UI post | the destructor, `InvalidateAndWait` |

One owner uses a ticket without capturing itself: `calls::CallStack`'s `chrome_self_` binds the chrome refresh posted
to the UI thread (a copy of the app's callback). The destructor, `ResetSessionsOnOwner` and `Shutdown` invalidate it,
so a queued refresh never runs after them.

## Tickets borrowed from below

pp-cpp-mesh's `MeshConnectivity` owns the ticket for the objects a mesh stop replaces (`ObjectsToken`,
`ObjectsSnapshot`); the list it belongs on is mesh's. Two places here carry it into work they queue, so the work does
nothing once a stop replaced those objects:

- `delivery::PeerPort` (`peer_rpc/PeerPort.cpp`), `MeshPorts::Prefetch`: the association it posts to the mesh lane.
- `calls::CallHopMediaRelayDeps::objects_alive` (`hub/CallHopRelayDeps.h`; CALLS.md, A2): the relay deps' objects.

## Weak, not a ticket (rule 5)

These hold their state weakly; their inbound handlers and finishes lock a `std::weak_ptr` and do nothing once the
transport is gone. They capture no raw self into queued work, so they are not on the rule 7 list:

- `delivery::AmpDirectChatTransport`, `delivery::AmpAccountCardTransport` (`weak_ptr<Impl>`; in `net_binding/`)
- `messaging::AmpChatHistoryTransport`, `messaging::AmpChatBlobTransport` (`weak_ptr<Impl>`; in `net_binding/`)
- `delivery::AmpRelayWatch` (`weak_from_this` on its state; in `net_binding/`)

Messaging's two transports are also shared outward: `messaging::PeerTransports` (`hub/`) hands them out as
`std::shared_ptr`, and its header holds the rules. A holder that keeps one past a call (the downloads, chat sync, an
upload's options) keeps a `std::weak_ptr`; a call or a started job locks it and holds it to its end. `Detach` stops them
and lets go: a stopped transport is an empty shell (no port, no callback into the hub's side, no profile key) whose every
call answers "detached" at once, and the last holder frees it on any thread. `Detach` waits for no one.

Where the rules show up in checks: `check_owner_runners.sh` keeps posting, scheduling and waiting to a hub's runner
(AGENTS.md).
