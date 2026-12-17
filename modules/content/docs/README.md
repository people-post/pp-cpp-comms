# content — capability docs

The file reference messages and posts carry (`ContentRef`, `common/content`), the profile's content store —
content-addressed private and public realms (`CasStore` over the `IObjectIndex` port), the library, private content by
hash — the attachment content cipher (`AttachmentContentCipher`), sealing and opening a file by reference
(`SealedContent`), and relay files: uploading sealed content, downloading it, deleting our copy, whether one is gone
(`RelayFileTransfer`, `RelayFile`, `RelayFileUrl`), with the large-transfer lanes and the transfer metric. The records
plane's: below delivery (whose message codec carries the reference), messaging (attachments) and posts (their media)
alike. Chat's attachment policy (views, suppression, the RAM cache) stays messaging's.

**Paths** (`modules/content/`, included as `"content/…"`, namespace `pp::content`; cpp-source-layout CS006): [`content/`](../) — the content store, the library, the cipher, relay files and the large-transfer lanes — and [`types/`](../types/) (the file reference, `ContentRef`).

**Not here (yet):** chat's attachment policy — what to fetch and when, the views, the RAM cache, suppression, staging
and resume, the race of a direct push with the server upload — stays messaging's (`domain/attachments`). So do the
peer-direct blobs (`/pp/blob/1.0.0`): a peer may fetch a blob when it is the thread's peer, a conversation question; they
come here with the conversation layer.
Its targets are in [`CMakeLists.txt`](../CMakeLists.txt) (`pp_content_common`, headers only; `pp_lib_content`; `pp_domain_content`; and `pp_lib_content_testing` with the
index in memory for tests); its tests carry the CTest label `capability:content`.

**Below it:** people, payment, net and the base. Its SQLite index is the app's (in the app's storage).

This folder holds the capability's own docs: documentation lives with what it describes.
