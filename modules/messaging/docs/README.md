# messaging — capability docs

Chat on top of delivery: its stores (as ports; the SQLite ones are the app's), inbox, a group's chat (its pairwise copies, mentions), attachments, history, voice messages and the conversations hub. A group's membership — rosters, invites, links, roles, the member check and their workflows — is the conversation's; the hub owns its workflows and fills their port to messaging's sends (`HubGroupMembershipMessaging`). A thread's key state (a private chat's PSK, a public chat's device lock, the epoch bump) and admission (who gets a relay grant, the stranger hold) are the conversation's too; the delivery orchestrator keeps the key actions as forwards onto the conversation's coordinators, since it sends them, and the hub its preferences (`HubPolicyPrefs`).

**Paths** (`modules/messaging/`, included as `"messaging/…"`, namespace `pp::messaging`; cpp-source-layout CS006): [`messaging/`](../) — the inbox, its stores' ports, history, the receive router; [`attachments/`](../attachments/) — chat attachments; [`voice/`](../voice/) — voice messages, on media's devices; [`hub/`](../hub/) — the conversations hub, its facade and the profile's data.

**Below it:** account, the conversation (its threads and their store ports, a group's membership, the thread-bound keys, admission), delivery, pricing, media, content and what is below them.

## Docs about it

- Transport under its chat, history and blob channels on the mesh: [pp-cpp-amp's docs](https://github.com/people-post/pp-cpp-amp/blob/main/README.md#docs)

This folder holds the capability's own docs: documentation lives with what it describes.
