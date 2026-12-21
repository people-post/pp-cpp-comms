# messaging — capability docs

Chat on top of delivery: its stores (as ports; the SQLite ones are the app's), inbox, a group's chat (its pairwise copies, mentions), attachments, history, voice messages and the conversations hub. A group's membership — rosters, invites, links, roles, the member check and their workflows — is the conversation's; the hub owns its workflows and fills their port to messaging's sends (`HubGroupMembershipMessaging`). A thread's key state (a private chat's PSK, a public chat's device lock, the epoch bump) and admission (who gets a relay grant, the stranger hold) are the conversation's too; the delivery orchestrator keeps the key actions as forwards onto the conversation's coordinators, since it sends them, and the hub its preferences (`HubPolicyPrefs`).

**Paths** (`modules/messaging/`, included as `"messaging/…"`, namespace `pp::messaging`; cpp-source-layout CS006): [`messaging/`](../) — the inbox, its stores' ports, history, the receive router; [`attachments/`](../attachments/) — chat attachments; [`voice/`](../voice/) — voice messages, on media's devices; [`hub/`](../hub/) — the conversations hub, its facade and the profile's data.

**Below it:** account, the conversation (its threads and their store ports, a group's membership, the thread-bound keys, admission), delivery, pricing, media, content and what is below them.

**Node relays on the facade** (since v0.46.0): `AcceptRelayInvite` joins through `RelayInvites::Join` (refused with `relay_invite_ended` for an invite the relay no longer takes, its line then reading ended); `DeclineRelayInvite` is "Not now": it hides the invite on this device, nothing sent (since v0.47.0); `RelayInvitesIssued` reads `joined` as the owner's relay last said (`account_card`: in the 6-hour relay check, and read again off-thread when the list or the chat with the invitee is opened, at most once per 3 minutes per invite); a sent copy of an opening another device of ours sent keeps the invite here too (`MeshDeliveryOrchestrator::SetOnSiblingCopy`); `NodeRelayPayStatus`, `NodeRelayPayQuote` and `NodeRelayOffersAnswer` write the invitee's Local pay lines (data only: `ReadNodeRelayLine`) when they find a new fact, and drop a relay that says `"membership": "revoked"` (`NodeRelayPayment::revoked`); `SetNodeRelayEnd` passes our relay's end notice through (`RelayPaymentClient::SetEnd`); `NodeRelayLinkText` gives our relay's link to share (`relay_not_listed` for one not ours).

## Docs about it

- Transport under its chat, history and blob channels on the mesh: [pp-cpp-amp's docs](https://github.com/people-post/pp-cpp-amp/blob/main/README.md#docs)

This folder holds the capability's own docs: documentation lives with what it describes.
