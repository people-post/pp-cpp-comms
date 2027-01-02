# Message encryption (E2E)

The normative text for the comms modules' message encryption: its codecs live in `modules/delivery/` (the group copy's in `modules/messaging/`), the key-state coordinators in `modules/conversation/`.

**Tier:** contract

Normative spec for symmetric end-to-end encryption of P2P chat message bodies. **Three tiers** (private direct, public direct, group) — all product P2P uses ciphertext on the wire (the app's chat-storage D089, [E021](../../projects/e2e-message-crypto/DECISIONS.md#e021--three-chat-tiers-both-direct-tiers-e2e-d089)). Planning, phases, and ADRs live in [projects/e2e-message-crypto/](../../projects/e2e-message-crypto/).

**Related:** the app's P2P_MESSAGING, WIRE_SCHEMAS, COMPATIBILITY and DATA_LAYOUT.

**C++ wire profile:** pp-cpp-common's `common/Serialize.hpp` (`WireLenUtf8`, `WireLenBytes`); Binary Wire Profile (D088) in the app's WIRE_SCHEMAS.

## Overview

- **256-bit pre-shared key (PSK)** per `PeerSessionKey` on direct tiers (`e2e`, `e2e_public`).
- **Private direct (`e2e`):** PSK distributed out-of-band with mandatory fingerprint verification (E011).
- **Public direct (`e2e_public`):** hybrid KEM auto-key (E013/E024); encapsulate to the recipient **account** ML-KEM-768 (**M015**).
- **Peer keys** (signing and KEM) come from **account cards** that prove themselves against the Account ID (the app's ACCOUNT_CARD, E028): the card store, the peer's own devices, the relay directory when one is configured, the chain `[later]`. No source is trusted; none is required.
- **HKDF-SHA256** derives per-epoch session keys from the PSK.
- **XChaCha20-Poly1305** (libsodium AEAD) encrypts the message body with canonical associated data (AAD).
- **ML-DSA-65** (FIPS 204) signs the outer relay envelope, with the sender's signing key (`IPeerSigningKeyResolver`).
- Relay sees ciphertext on both direct tiers; plaintext **binary `ChatPayload`** (D087) is inside the AEAD layer only.
- **No `public_relay`** — reject plaintext direct wire (the app's chat-storage D090, [E023](../../projects/e2e-message-crypto/DECISIONS.md#e023--no-public_relay-wire-value-d090)).

## Threat model (v1)

| Adversary capability | Protected by |
|----------------------|--------------|
| Relay reads E2E body | AEAD ciphertext |
| Relay forges E2E ciphertext without PSK | AEAD + seq in AAD |
| Relay forges envelope (wrong sender) | ML-DSA-65 verify + pinned peer signing key |
| Relay or any carrier substitutes a peer's keys | signing key hashes to the Account ID; KEM key needs the account's binding (account cards) |
| Network replay of captured E2E blob | `sender_seq` in AAD + ingest rules |

Not protected in v1: traffic metadata. Local disk: identity, PSK, and transcript bodies/previews/memory under the PIN/DEK vault (the app's AT_REST_ENCRYPTION, chat-storage **D102**); transcript metadata (timestamps, delivery, titles) stays plaintext.

## Algorithms

| Layer | Algorithm | Library |
|-------|-----------|---------|
| Message body | XChaCha20-Poly1305 | libsodium |
| Key derivation | HKDF-SHA256 | libsodium |
| PSK fingerprint | BLAKE2b-256 | libsodium |
| Master PSK | 32 random bytes | libsodium `randombytes_buf` |
| Relay envelope sig | ML-DSA-65 | `pp-cpp-crypto` (`mldsa-native`) |

## Key material

### Master PSK

- 32 bytes from CSPRNG; fingerprint = BLAKE2b-256(PSK) as grouped hex.
- Initial setup (E011): either peer generates; export raw base64 + fingerprint OOB; peer imports; both confirm fingerprint before first send (`psk_verified_at` on `chat_targets`). Rotation: export/import `pp-browser-psk-bundle-v1` JSON (see the project's [DESIGN](../../projects/e2e-message-crypto/DESIGN.md#rich-oob-psk-bundle-e020d086)).
- **Public direct (`e2e_public`):** a session is between **two devices** (the app's multi-device M021): a message goes as one copy per device on the recipient's account card, each opened by encapsulating to **that device's** ML-KEM-768 and numbered in that device pair (`PeerSessionKey.peer_device`; the session's epoch, our own `sender_seq` there). While the sender knows none of the recipient's devices (a first contact) it goes as one **account copy**, encapsulated to the recipient **account** ML-KEM-768 (E024 / M015) and numbered by the sending device's account copies; every device of the account reads it. → `master_psk` via HKDF `info = "auto-key-v1|channel:e2e_public"`. A session already open is used as stored: the peer's KEM key (a directory lookup when it is not kept) is asked for only to open one (`EnsureE2ePublicMasterPsk`). `body.e2e.key_init_b64` on every message under a session the sender opened until the peer has been heard under it, with the sender's account card in `body.e2e.sender_card` (the app's ACCOUNT_CARD) so the peer can verify the sending device and answer every device of the account without any lookup. **Pair convergence** (`ReconcileE2ePublicSession`, after the envelope signature verifies): the receiver reads under its stored session for the epoch, else under the session the envelope's `key_init` opens (encapsulated to its own account KEM, so only the peer could have made it). Read under the stored one: a session we opened is confirmed (stop attaching `key_init`), and the envelope's signed timestamp is remembered as the latest the peer wrote under it. Read under the `key_init`: the peer is on that session and we move to it — unless both opened at once and ours, unconfirmed, has the lower session id (`AutoKeySessionId` = BLAKE2b-256 of the `key_init`), in which case the peer moves to ours; or unless the envelope was signed no later than the peer's latest write under our session (a late or replayed opener: the peer has since moved on; both timestamps are the peer's clock). A remembered timestamp more than 5 minutes ahead of this device's clock gives way to the next one that is not: the peer's clock was put right (pp-specs programs/outside-time, rule 2c). While both are that far ahead, the peer's own times are compared as they are. On the control lane this runs after the freshness and first-sight checks. Opening a pair's session and reconciling it are serialized on the device: two sends that find no session at once share the one the first opens, so no `key_init` goes out for a session this side then drops. A lost first message and both sides opening at once converge instead of locking the pair out. A reinstall or a restore is a **new device** (a new PeerId, M021): its pairs are new, opened by whichever side writes first with a `key_init`, so there is nothing to converge; a side that lost a session it had confirmed while keeping its device reads nothing the other sends under it until it writes again (its new `key_init` moves the pair). What does **not** converge is one account-level session that several devices of an account each open: the peer keeps the last opener it read, and an account copy then opens on that device only (a bug the app tracked as B186). So the **control lane** goes per device like the chat stream (the app's multi-device M024): one record with a copy per device on the peer's newest card, each under that device pair's session (the chat stream's own; `sender_seq` 0, its `key_init` riding while the pair is unconfirmed); the account copy only for a peer we hold no card for (a first contact). A device that finds a verified lane record with no copy for it, or an account copy it cannot open, shows the sender its card (`device_list`, at most once per account per 10 min), so the sender's next record has a copy for it; a device copy that does not open (its pair's session lost here) shows nothing, since the sender already knows this device. Every copy that does not open logs `control.unreadable` (the app's DIAGNOSTICS); the copy is not asked for again. A call's media key rides the lane message itself (`media_key_b64`, the app's WIRE_SCHEMAS), with no wrap of its own: the copy it rides is the wrap. A device that got its sessions back without its message numbering (*Reset chats*, or a `profile.db` too old to upgrade) holds them `restart_pending`: its next send in the pair moves to `session_epoch + 1` from `sender_seq` 1 under a fresh session (`key_init`), the old master kept as retired for the old epoch. A receiver reading a `key_init` at a higher epoch than its own retires its master at its epoch and moves to the new epoch and session; an envelope at a lower epoch than the stored session leaves the session alone. Linked devices share that account KEM so any of them can open account-scope `key_init`. Device-lock rekey (**E027**): system `control_type=psk_rotate`; new PSK in `key_init_b64` wrapped to account KEM or conversation KEM (never under the old PSK); `detail` binds `key_init_hash`. Account-scope chats do not auto-`rotate_psk`. Quiet auto-rekey only when both sides are device-bound. Relay must not learn `master_psk`. Private (`e2e`) does not use this handshake.

### Session key (HKDF — E015)

```
session_key = HKDF-SHA256(
  ikm   = master_psk,
  salt  = "pp-browser-msg-v1",
  info  = "channel:{channel}|epoch:{session_epoch}"
)
```

- `channel`: `e2e` (private) or `e2e_public` (public) — both encrypted (D090).
- `session_epoch`: uint32; bumped on rotation. Both peers derive the same key from shared PSK + `(channel, epoch)` — identity strings are **not** in HKDF `info`.
- PSK columns live on `profile.db` → `chat_targets` (same row as seq/epoch).

### Identity in AAD and wire (D079)

- **`sender_contact_id`** on wire = sender's **Account ID** (`account:…`; there are no `relay:` ids — multi-relay MR001).
- **`peer_contact_id` in AAD** = recipient's communicating identity value (from sender's view).
- **`Contact.id`** and **`local:self`** are never in AAD or relay envelope.
- **`thread_id`** is never in AAD or relay envelope.

## AEAD associated data (AAD)

`aad_version = 1` only. Big-endian integers. Identity and id strings use **LenUtf8** (D088).

| Offset | Size | Field |
|--------|------|-------|
| 0 | 1 | `aad_version` = `1` |
| 1 | 1 | `channel`: `0` = `e2e`, `1` = `e2e_public` (E023) |
| | var | `peer_contact_id` — **LenUtf8** |
| | var | `message_id` — **LenUtf8** |
| | var | `sender_contact_id` — **LenUtf8** |
| | 8 | `sender_seq` (u64 BE) |
| | 4 | `session_epoch` (u32 BE) |
| | 8 | `timestamp` (i64 BE) |

**Sender** sets `peer_contact_id` to recipient identity, `sender_contact_id` to own identity.

**Receiver** verifies before decrypt: `peer_contact_id` = local self identity; `sender_contact_id` = `envelope.sender_contact_id`; remaining fields match signed envelope. Wrong AAD → hard fail.

## AEAD plaintext (E010)

Binary **`ChatPayload` v1** — AEAD plaintext. Layout: the app's WIRE_SCHEMAS § ChatPayload (`delivery/ChatPayloadCodec.*`).

**Vector A fixture** (`text="Hello"`, plain default):

| Field | Value |
|-------|-------|
| **`bytes` (hex)** | `0100000000000000000548656c6c6f` |

Max decrypted size: **128 KiB** (`kMaxE2ePlaintextBytes`). Check length before `ChatPayloadCodec::Decode`; reject trailing bytes.

**Group copies (group-chat G018 items 5, 7):** the plaintext is a *group copy* — `group_copy_version` u8 `2`, `group_id` LenUtf8, `statement_epoch` u64, `changes_hash` LenUtf8, the ChatPayload LenBytes, nothing after (the app's WIRE_SCHEMAS § Group; `messaging/GroupE2ePayloadCodec.*`) — under the same AAD as a 1:1 `e2e_public` message in that device pair. The relay never sees the group id; the receiver reads it after decrypting, then checks the roster. **Sign v3** (with `route.group_id`) is no longer produced or read: a clean cutover (unreleased product).

## Encrypted payload blob

Binary inside `body.e2e.payload_b64` (RFC 4648 base64):

| Offset | Size | Field |
|--------|------|-------|
| 0 | 1 | `payload_version` = `1` — also the blob's AEAD id (`1`, xchacha20-poly1305: a typed blob, the app's SIGNED_EXTENSIONS § Typed blobs) |
| 1 | 24 | `nonce` (random in production) |
| 25 | var | ciphertext + Poly1305 tag |

The receiver reads that first byte as the AEAD id before it verifies (envelope v4, the receiver's order): an id this build does not know is a newer app's envelope, read as a higher `envelope_version` is (the app's WIRE_SCHEMAS § Envelope). A `payload_version` byte above `1` met after that (the blob is in the signed copy hash) is a newer app's, not a broken one: the receiver stores an "update to view" row in its place, consumes its `sender_seq` and marks the sender as using a newer app (`AppError::NewerFormat` → `ReceiveFailure::NeedsUpdate`). So is a higher `group_copy_version`, or a higher ChatPayload `payload_version` / `sub_version`, once the AEAD opened. Anything else that fails — `0`, a short blob, the AEAD tag, the signature — is a hard refusal, as before: crypto stays strict.

API: `crypto_aead_xchacha20poly1305_ietf_encrypt` / `_decrypt` with `npub` = nonce, `ad` = AAD, `k` = session_key.

## Relay envelope (e2e)

```json
{
  "envelope_version": 4,
  "message_id": "uuid",
  "sender_contact_id": "account:alice…",
  "route": { "kind": "direct", "channel": "e2e" },
  "sender_seq": 42,
  "session_epoch": 1,
  "body": { "e2e": { "payload_b64": "…" } },
  "timestamp": 1719662400123,
  "signature": "…"
}
```

| `e2e` / `e2e_public` | `{ "e2e": { "payload_b64": "…" } }` |
| `e2e_public` opening a session | `{ "e2e": { "payload_b64": "…", "key_init_b64": "…", "sender_card": { …account card… } } }` |

`sender_card` appears only with `key_init_b64`, must be the account card of `sender_contact_id`, and is checked on its own (it is signed by the account it names), so it is not part of the envelope signing bytes. It speaks for the sender only when newer than the card the receiver keeps: an older card cannot bring back a device taken off the list.

A copy that has no room for the card in one relay record goes without it, and the card goes first in a record of its own: the control lane's `device_list` notice, left at the same relay (or sent over the same link) and kept there as long as a message, with no wake. The receiver keeps the card once the notice's signature is checked, then reads the message with it. A relay that does not take the notice is not given the message.

Reject envelopes with `thread_id`, `public_relay`, `body.content_b64`, or an older (or missing) `envelope_version`. A higher one is a newer app's and is not verified — its signed bytes are a layout this app does not know: its routing and numbering are read loosely, its seq is closed as empty (never filled with a row, so a verified message at that seq is still taken as a late fill) and the chat shows "update to view" (the app's WIRE_SCHEMAS § Envelope). Nothing it carries is decrypted, kept or acted on: crypto stays strict. The same holds for an envelope of this version that names an algorithm id this build does not know (its `signature`, a `key_init_b64` or a `payload_b64`), and for one whose signature verified but whose extension area holds a critical entry this build does not understand.

## Canonical relay-envelope signing bytes (E014)

Do **not** sign JSON dump. Build fixed binary bytes, then sign them with ML-DSA-65 (`EnvelopeSigner::BuildSignBytes`, `EnvelopeSigner::Sign`). String fields use **LenUtf8** (D088). Envelope **v4** (release-compatibility SIGNED_FORMATS § 2.1; the app's SIGNED_EXTENSIONS § Signed bytes):

```
"pp-browser:relay-envelope" 00 ‖ u8 4
‖ u8 route_kind ‖ u8 channel ‖ i64 timestamp
‖ LenUtf8 message_id ‖ LenUtf8 sender_contact_id ‖ LenUtf8 sender_device
‖ u64 copies, by recipient_device: LenUtf8 recipient_device ‖ u32 session_epoch ‖ u64 sender_seq
                                   ‖ LenUtf8 key_init_b64 ("" when none) ‖ copy hash (32)
‖ ext area
```

- **Domain** (25 bytes, then NUL): no `-vN`. The `u8` after it is `envelope_version` (one version: no separate sign version).
- `route_kind`: `0` direct, `1` group, `2` control; `channel`: `0` `e2e`, `1` `e2e_public` (the control lane: `1`), `0xFF` none (a group).
- Copies in `recipient_device` byte order; the account copy's `recipient_device` is empty. `key_init_b64` is signed as its base64 text (the typed KEM ciphertext's).
- **ext area**: u64 BE length of the entries, then the entries (`ext_b64` decoded; empty: eight zero bytes). Last. One type is defined for the envelope, `sender_card`, below.

**The `sender_card` entry** (type `0x000a`, not critical; pp-specs `contracts/EXTENSION_TYPES.md`; `delivery/SenderCardEntry.h`): which account card the sending device signed under. Its value is 8 bytes, a u64 BE: the `issued_at` of the newest account card of its own that the device holds as it signs, as that card states it. It goes from 1 to 2^63 − 1, the numbers a card's `issued_at` can be. An entry of another length, 0 or a higher number says nothing, and the envelope is as good without it. Every envelope a device signs carries the entry, a history answer's too, unless the device holds no card of its account. Beside the signature, `body.e2e.sender_card_at` says the same number: it is still written, for a receiver that does not read the entry. A reader takes the entry's number wherever the entry says one, and the field's only for an envelope whose entry is absent or says nothing. Before the signature can be checked (no card kept, or the device not on it) either number is only a hint to ask that device for its card.

**Signer:** the sending device's ML-DSA-65 key (its PeerId's), not the account's (M021). The receiver takes that key from the sender's account card — the carried `sender_card` when it proves itself and is newer than the one kept, else the kept one — and refuses a device the card does not list.

**A device proven:** an envelope whose signature verifies proves its sending device to be the account's, and the proof is kept with the account's card when the envelope was signed under that card: its `sender_card` entry names that card's `issued_at`, exactly (`PeerCards::NoteDeviceProvenForCard`). An envelope naming another card proves nothing, whatever its time. One whose entry is absent or says nothing is judged by its time instead: it proves when it was signed no earlier than the card (`PeerCards::NoteDeviceProven`), which compares two devices' clocks; this stays until the oldest supported writer writes the entry. A newer card keeps the proofs of the devices it still lists. A Blocked account's envelope is dropped, but first proves its device the same way, against the kept card alone: a card it carries is not read, and nothing is asked or answered.

Everything the receiver acts on is signed: the blob it decrypts (and, inside it, the group a group copy files into), the AutoKey session it may move to, and which device sent it and which device it is for.

**Body shape (M022):** every envelope carries 1–8 copies (one per recipient device, at most one account copy); no envelope names a group; the control lane carries a copy per device or the account copy, as a direct record (M024). A sealed envelope is at most 128 KiB on a relay (pp-specs `contracts/relay/AMP.md`, Limits): copies that do not fit together go in several envelopes of the same `message_id`, each signed and with its own `order_key`; a device reads the one with its copy and passes over the others (`delivery/RelayRecords.h`). A group copy is a pairwise `e2e_public` message at the copy's `session_epoch` — its device pair's epoch, not a group's (G011): read and kept as a 1:1 message is (`ReconcileE2ePublicSession`); a group never selects, opens or writes a pair's session by any other epoch. Signer and parser refuse anything else, and unknown route kinds.

**Copy hash:**

```
copy_hash = BLAKE2b-256( 0x02 || LenBytes(decoded copies[i].payload_b64) )
```

(`LenBytes` / `LenUtf8` = u64 BE length + bytes.) The hash covers exactly what the copy's device decrypts; one signature covers every copy, so none can be moved to another device, dropped or added.

Only **`body_kind = 0x02`** (E2E ciphertext blob) — no plaintext path (D090).

`signature` on wire: base64 of the typed signature — the algorithm id `1` (ml-dsa-65), then the 3309-byte signature (3310 bytes). A signature verifies only with a key of the same id. Signing is hedged (randomized), so there is no frozen signature vector: tests sign and verify; the sign bytes are frozen (`envelope_vectors.json`, [§ Frozen test vectors](#frozen-test-vectors)).

**Receiving** (the receiver's order, the app's SIGNED_EXTENSIONS § The receiver's order): `ParseRelayEnvelope` reads the version (older: refused; newer: a newer app's, read loosely), then the fields and the area (malformed: refused); the receive pipeline reads every typed blob's id (`EnvelopeSigner::UnknownAlgorithm`; unknown: a newer app's, nothing verified); `EnvelopeSigner::Receive` then verifies with the sending device's key (a forgery: refused) and reads the area's critical entries last (none understood at release 1: a newer app's, shown as "update to view" with its seq closed).

Peer verify keys: `PeerSigningKeyStore` / `PeerKemKeyStore`, filled from account cards (the app's ACCOUNT_CARD § Resolving keys, E028; pp-cpp-core `core/people/`). Inbound verify before decrypt. An account's signing key is kept only if it hashes to the Account ID it is filed under (self-certifying; `AccountIdFromMlDsaPublicKey`), whichever source offers it (card store, `sender_keys`, the peer's devices, a contact card, the directory), and a directory answer must be for the account asked. The account KEM key is kept only with the account's own binding, KEM binding v2 (pp-cpp-core `core/crypto/KemKeyBinding.h`, the app's ACCOUNT_CARD § KEM binding): its signature over domain `pp-browser:kem-binding` + NUL, version u8 `2`, the typed account signing key and the typed KEM key, and the extension area. The relay stores the binding from `register/finish` and returns it with every directory entry (`kem_binding_b64`); a key without a valid binding is refused, so no carrier, the relay included, can substitute one. The keys a card carries and the stores hold are typed; what `HybridKem` and `MlDsa` take is the raw key after the algorithm id (pp-cpp-core `core/people/CardKeys.h`).

## Send / receive pipeline (e2e)

1. Build binary `ChatPayload` → canonical AAD from envelope fields → `MessageCipher::Encrypt` → blob → base64 → `body.e2e.payload_b64`.
2. `EnvelopeSigner::BuildSignBytes` → sign.
3. Receive: skip a copy for another device of ours (`recipient_device` set and not ours) → verify with the sending device's key from the sender's card (keep a carried, newer card once it verified) → resolve PSK for `envelope.session_epoch` in the copy's session (the device pair's, or the account's for an account copy; its `key_init` opened with this device's or the account's KEM key) → decrypt with AAD from envelope → `ChatPayloadCodec::Decode` → ingest, numbered per sending device. After the signature verified, a refusal never leaves the sender's seq waiting: a newer format is stored as "update to view", and a message refused on its content (a membership or control update that does not apply, the reaction cap, a `psk_rotate` refused) — or a system kind this build does not know that carries no fallback text, dropped unseen (MK009) — has its seq consumed: closed as empty (`empty_closed_seqs`: a resend is a late fill, refused or applied again, never a gap repair), or in a private chat passed in its turn ([§ A private chat's numbers](#a-private-chats-numbers)). Only an epoch advance waits for a stored message (the next one at that epoch moves it).

Outbound HKDF uses `chat_targets.session_epoch`; inbound uses `envelope.session_epoch` (E019).

### A private chat's numbers

A private chat (`e2e`) has one run of numbers per side and epoch, from 1 to `kMaxSenderSeq` (2^62); one above it is refused in every channel, and no message of ours is numbered past it. `contiguous_peer_seq` is the run's end: nothing up to it is missing. The rows held say which numbers after it are there; no window and no list of closed numbers is kept for it. Where a message that verified and decrypted goes (`conversation/E2eIngestClassifier`, `conversation/ThreadTimelineIngest`):

| Its number | What happens |
|---|---|
| the next after the run | taken; the run goes on through what is held after it |
| further ahead, however far | taken; the chat is in `Gap` until nothing before its newest message is missing |
| at or below the run, where no message is held | taken, as a late one |
| held, by the same message | dropped: a duplicate |
| held, by a different message | the chat is marked compromised: two messages at one number alone mark one |
| at or below the floor of a cleared chat, the same message removed there | dropped: a duplicate |
| at or below the floor, another message removed there | the chat is marked compromised |
| at or below the floor, none removed there | taken, as a late one |
| at or below a floor whose removed messages were not kept | dropped |
| the first of an epoch the peer moved to, not number 1 | taken; the chat is in `Gap`: those before it are missing, unless they came in their turn and were refused |

The floor is the highest number seen of the peer before the chat was cleared or deleted. Beside it a store keeps, of each of the peer's messages it removed, the number and a digest of the message's id, nothing of its text, for as long as the floor stands: until the chat moves to another epoch, or the chats are reset (`IThreadSync::GetRemovedAtSeq`).

A gap ends by the missing messages, or:

- **By the sender's own device.** A page of history that came over our own link to a device, with two messages next to each other on it that this device signed itself and that its account's kept card lists: the device has none between them to give, and the run goes past their numbers. It may have had some: a responder leaves out of a private chat's page its messages that failed or still wait, those cleared there, and an annotation it cannot serve. A page of anyone else, one with messages that did not read, and an empty one end nothing.
- **By the sender's own device, at the start of an epoch.** The same device, asked for the numbers from 1, gave a page that begins with the first message held here, signed by itself: it holds none before it, and the run begins there. Not in a chat with a floor.
- **By the person.** `ConversationsFacade::ContinueWithoutMissing`: the run goes to the newest message.

A message that comes after any of these is taken as a late one. A gap is asked for as a whole, from the nearest message held before it (or the floor) to the nearest after it, both in the ask, a page after another: when a message opens it, and each time the chat is opened. A message whose number is among those missing, or the next after the newest, opens none and asks for nothing, in whatever order they come. One ask of a chat runs at a time; gaps that open meanwhile are asked for together after it. It holds up nothing that comes after it.

A copy of a newer app, whose signature this build cannot check, is passed only as the very next number of the run: its number is nobody's word.

## Code

The message formats are the delivery module's (`modules/delivery/`; the app's capability-repos CR020, CR022); the AEAD blob both
messages and the at-rest store use is pp-cpp-core's (`core/crypto/`); generic pieces are pp-cpp-crypto's.

| Component | Where | Role |
|-----------|-------|------|
| `SessionKeyDeriver` | `modules/delivery` | HKDF-SHA256 |
| `CanonicalAad` | `modules/delivery` | Build/parse AAD |
| `PskBundleCodec`, `PskFingerprint`, `AutoKeyEstablishment` | `modules/delivery` | PSK bundles, their fingerprints, `key_init` |
| `EnvelopeSigner` | `modules/delivery` | Envelope v4 signed bytes, signing, the receiver's order |
| `IPeerSessionStore` | `modules/delivery/types` (the app fills it on SQLite) | PSK + retired epochs + public `key_scope` / conversation KEM on `chat_targets` |
| `AttachmentContentCipher` | `modules/content` | Per-file attachment key and AEAD |
| `MediaKeyWrap` | [pp-cpp-realtime](https://github.com/people-post/pp-cpp-realtime)'s `modules/live` | A broadcast's media key wrapped for a viewer (a call's key rides its lane copy, M024) |
| `MessageCipher` | pp-cpp-core `core/crypto` | AEAD encrypt/decrypt |
| `EncryptedPayload` | pp-cpp-core `core/crypto` | Blob codec + base64 |
| `ReplayWindow` | pp-cpp-crypto (`crypto/ReplayWindow.h`) | Seq acceptance helper (D013 classifier, `conversation/E2eIngestClassifier`, is authoritative); in memory, so the classifier starts it at the persisted `contiguous_peer_seq` (`CatchUpTo`); not in a private chat, where the rows held say it |

Implementation: [projects/e2e-message-crypto/PHASES.md](../../projects/e2e-message-crypto/PHASES.md) phase c1.

## Frozen test vectors

The envelope v4 signing bytes are frozen in pp-specs `vectors/envelope_vectors.json` (`modules/delivery/tests/envelope_vectors_test.cpp`: a fixed envelope with an empty area, with one unknown non-critical entry and with the `sender_card` entry, and signed fixtures with the receiver's verdict: accepted, older, update needed before and after verifying, forged, malformed; and what each `sender_card` value says) and by hash in `modules/messaging/tests/envelope_signer_test.cpp`. Identity strings in these vectors (`relay:alice123`, …) are test inputs only — any string works there.

The values below are what this code seals, opens and hashes; the tests named with each assert them. Regenerate the AEAD values with `projects/e2e-message-crypto/tools/gen_aead_vectors.py` (it agrees with the code) and ChatPayload bytes with `chatpayload_codec.py`.

### Copy hash — envelope v4

What a copy's hash covers (`EnvelopeSigner::CopyHash`): `BLAKE2b-256(0x02 ‖ LenBytes(payload))`, the payload being the decoded `payload_b64`. Any bytes work as the input; these are the AEAD vector's as first published, before E023. Asserted by `modules/messaging/tests/envelope_signer_test.cpp` (`CopyHashMatchesFrozenVector`).

| Field | Value |
|-------|-------|
| `payload_b64` | `AQABAgMEBQYHCAkKCwwNDg8QERITFBUWF1vPScnCPAVe+dnJiV9kKBztMM3qj/Hi+RhfLy6wlhU=` |
| **`copy_hash` (hex)** | `f046c5fdbe2e312864d2dc1386e8c63eda7062f3ce2a2c1abed3860a1a566f3c` |

### HKDF (E015)

| Field | Value |
|-------|-------|
| `master_psk` (hex) | `000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f` |
| `salt` | `pp-browser-msg-v1` |
| `info` | `channel:e2e\|epoch:1` |
| **`session_key` (hex)** | `f7dab69eb0c862df230bc383c1dea363637a6caf2d46d7b57d1b45b5526a7358` |

### AEAD / codec

Alice (`relay:alice123`) → Bob (`relay:bob456`).

| Field | Value |
|-------|-------|
| `session_key` (hex) | `f7dab69eb0c862df230bc383c1dea363637a6caf2d46d7b57d1b45b5526a7358` |
| `nonce` (hex) | `000102030405060708090a0b0c0d0e0f1011121314151617` |
| **`aad` (hex)** | `0100000000000000000c72656c61793a626f62343536000000000000002436363065383430302d653239622d343164342d613731362d343436363535343430303031000000000000000e72656c61793a616c696365313233000000000000002a000000010000019063ddd3c8` |
| `plaintext` (hex) | `0100000000000000000548656c6c6f` |
| **`ciphertext+tag` (hex)** | `5bcf49c9c23c055ef9d9c9895f6428b28a7df9e3b0c3b45341495e71eb7547` |
| **`blob` (hex)** | `01000102030405060708090a0b0c0d0e0f10111213141516175bcf49c9c23c055ef9d9c9895f6428b28a7df9e3b0c3b45341495e71eb7547` |
| **`payload_b64`** | `AQABAgMEBQYHCAkKCwwNDg8QERITFBUWF1vPScnCPAVe+dnJiV9kKLKKffnjsMO0U0FJXnHrdUc=` |

`channel` is `e2e`, `0` in the AAD (E023). Bob decrypts with the same AAD bytes after field semantic checks. Asserted, sealed and opened, by `modules/messaging/tests/e2e_relay_crypto_test.cpp` (`TheContractVectorIsWhatThisCodeSealsAndOpens`).

### ChatPayload — Vectors B and C

| Vector | Logical | **`bytes` (hex)** |
|--------|---------|-------------------|
| B | `text="Café ☕"` | `01000000000000000009436166c3a920e29895` |
| C | `system` + LenUtf8 tail | `0101000000000000000b50656572206a6f696e656401000000000000000d6d656d6265725f6a6f696e65640000000000000005616c696365` |
