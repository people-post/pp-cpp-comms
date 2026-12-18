# File delivery

A file sent in a chat reaches its readers through a node relay the sender and the readers share, alone whenever every
reader can get it there; the sender's HTTPS relay is used only for a reader who cannot. Nothing a reader can fetch
today becomes unfetchable, and a reader who still cannot get a file asks the sender's device for it again.

The relay side is the store's contract: [pp-specs contracts/relay/STORE.md](https://github.com/people-post/pp-specs/blob/main/contracts/relay/STORE.md)
(proposed) — immutable opaque blobs named by a tree hash of their bytes, kept by holds. This project is the client's:
the attachment reference's version 2, which copies a send makes, the order a reader tries, the per-device capability
on the account card, and the file ask.

**Status:** Proposed (2026-12-18). Nothing is built.

| File | What |
|------|------|
| [DESIGN.md](DESIGN.md) | Today's path, reference version 2, the capability entry, the sender's rule, the fetch ladder, the file ask, what released apps see, limitations |
| [DECISIONS.md](DECISIONS.md) | FD001–FD010 (proposed) |
| [PHASES.md](PHASES.md) | The build, in order, once accepted |
| [CURRENT_STATE.md](CURRENT_STATE.md) | Where it stands |

Modules: `content` (the file reference, sealing, relay files, the store port), `delivery` (the ChatPayload codec, the
control lane, the recipients' cards), `messaging` (attachments: upload, fetch, staging, cleanup; the file ask's
families). The card entry's bytes are core's (`core/people`), fixed in
[DESIGN § The device_features entry](DESIGN.md#the-device_features-entry).
