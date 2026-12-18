# File delivery — design

Decisions in [DECISIONS.md](DECISIONS.md); the relay's side in [pp-specs FILES.md](https://github.com/people-post/pp-specs/blob/main/contracts/relay/FILES.md).

## Today's path

- **Sealing.** The sender's app seals each file once (`content/AttachmentContentCipher`): XChaCha20-Poly1305 under a
  fresh 32-byte key, one AEAD over the whole file. The ciphertext is staged (`OutgoingAttachmentStore`) until the
  message is sent; the plaintext of every sent file is kept in the profile's content store (`CopyAttachmentPlaintext`).
- **The reference.** The message carries the ChatPayload attachment tail (sub_version 1): `url`, `mime`, `filename`,
  `byte_length`, `content_hash`, `content_key`, `blob_nonce`. A decoder reads exactly those fields and refuses anything
  after them, so the tail cannot grow without breaking released apps ([FD001](DECISIONS.md#fd001--the-reference-never-changes)).
- **Copies.** A small file in a 1:1 chat (≤ 4 MiB, `kMaxDirectAttachmentBytes`) is pushed to the reader's device; after
  a 1 s head start the upload to the sender's HTTPS relay starts beside it, and the first to deliver sends the message.
  Anything else goes to the HTTPS relay (`blob/start`, PUTs, `blob/complete`): a share link that lasts 7 days and 10
  downloads.
- **Fetching.** A copy on the device, then the sender's device (`/pp/blob/1.0.0`; a file ≤ 4 MiB or with no `url`),
  then `url`. One whole GET, no ranges, no resume.

## The fetch handle

Both ends derive, per relay, a token and a `fetch_id` from the reference's `content_key` (FILES.md § The fetch
handle). The sender gives a node relay the `fetch_id` when it uploads; a reader who shares that relay with the sender
derives the same pair and asks for it. Nothing new travels in the message.

The key is the same at both ends on every path a reference takes: a retry or a resume (the staged ciphertext and its
key), a heal of a pushed copy (`EncryptWithNonce`: the same key and nonce, the same bytes), group copies, sent copies
to the account's other devices and chat history (the same ChatPayload row). A forward re-seals under a new key: it is
another file, with another handle.

## The device_features entry

What an account's devices can do, per device, on the account card: a **non-critical** entry in the card's extension
area (a reader that does not know it skips and keeps it; the card's signature still verifies).

```
device_features   type 0x0007 (proposed; the one registry of extension types for every signed object: pp-specs CARD_ENTRIES.md)
value = u8 n ‖ n × u32 BE features
```

- **`n`** is the number of devices on the same card, and the i-th `features` belongs to the card's i-th device. An
  entry whose `n` is not the card's device count reads as no entry (a stale entry never claims for a new list).
- **Bits:** `0` reads files from a node relay by the fetch handle; `1` speaks the file ask (asks, answers, keeps an
  offered place). Others are reserved: zero when written, ignored when read.
- **An account has feature k** when its newest card has the entry and every device's bit k is set. No entry, or one
  device without the bit: it has not.
- **Who writes it.** The device that issues the card (the main device). It sets its own bits directly, takes a linked
  device's bits from the link exchange, and a device's later change from that device's `device_features` notice
  ([§ The notices](#the-notices)). It re-issues and announces the card when the entry changes. A main device that does
  not know the entry never writes one: the account reads as having no feature, and everything goes as today.

## The sender's rule

For a message with a file, to recipients `R` (the 1:1 peer, or the group's members), with the sender's node relays
`N` (registrations held):

1. **A shared node** is a relay in `N` that every account in `R` lists in its card's `amp_relays`. None: today's
   path, unchanged.
2. **The node can serve files**: its `file-list` usage answers and `file-start` is not refused (`files_unavailable`).
   Otherwise: today's path.
3. **Node alone** when also, for every account in `R`:
   - its card has features 0 and 1 (every device reads node files and can ask);
   - its card's `delivery` is `first` (an `all` account told its contacts a node may not reach it: pp-specs
     CARD_ENTRIES.md § delivery);
   - and the node's usage says `reach` = `direct`, checked within the last hour (`reach_checked_at`; `unknown` reads as
     `punch_only`).
4. **Node and HTTPS** when 1–2 hold and 3 does not.
5. **A sender with no HTTPS file store** sends the node alone whenever 1–2 hold.

The one case this makes worse than today: node alone, the node off when a reader fetches, and every one of the
sender's devices off too. Today the HTTPS copy waits 7 days whoever is offline; here the reader waits for the node, or
for the sender to answer a file ask. Keeping the HTTPS copy whenever the sender has a store is one line: rule 3 gains
"and the sender has no HTTPS file store" ([FD004](DECISIONS.md#fd004--the-senders-rule)).

**Uploads.** The chosen copies upload side by side; the small 1:1 direct push races as today. Node and HTTPS: the
message goes when the HTTPS upload has ended and the node's has ended or had its grace (HTTPS's end + max(5 s, 25 % of
HTTPS's time)); a node upload still running then is cancelled and deleted. A node failure: HTTPS at once. Node alone:
the message goes when the node's upload completes; a node failure falls to HTTPS. A retryable HTTPS failure keeps the
send staged, as today, with a finished node copy remembered in the staged record.

## The fetch ladder

1. A copy already on the device.
2. The sender's device, for a file ≤ 4 MiB or one with no `url` (as today).
3. Each node relay that this device and the sender are both registered on (the sender's card, our registrations), by
   the fetch handle, on a direct or punched link only: its first answer within about 2 s, a miss (`BLOB_NOT_FOUND`,
   any refusal) or a stall goes on. Never raced with `url`: that would spend one of the HTTPS copy's downloads and
   fetch the bytes twice. No sender card: skipped.
4. `url`.
5. Places a file offer gave for this message ([§ The file ask](#the-file-ask)), newest first, until they expire.
6. On the person's request, a file ask, when the sender's account has feature 1; else "no longer available".

Whatever the source, the bytes are checked against the reference's hash and opened with its key; a failure goes on
down the ladder (the relay does not vouch for the bytes).

## The file ask

A reader who cannot get a file asks the device that sent it to put it where the reader can fetch it.

- **When.** Only on the person's request, after the ladder failed: it spends the sender's uplink.
- **Who may ask.** A reader of the message: the 1:1 peer account, or a current member of the message's group, from any
  of its devices. Checked by the answerer as `copy_ask` is: the asker's card, the group's roster.
- **To whom.** The sender's account, as an account copy on the control lane. Every device of it gets the ask; one
  answers: `to_device`, the device that sent the message (the envelope's sending device). When `to_device` is no longer
  on the account's newest device list (a replaced phone), the account's main device answers instead ([FD007](DECISIONS.md#fd007--who-answers)).
- **The bytes.** From the answering device's content store, re-sealed with the reference's own key and nonce: the same
  ciphertext, so the hash, the tag and the fetch handle are unchanged and the reference stays valid. No plaintext:
  `gone`.
- **Where.** A node relay in the ask's `can` that the answerer holds a registration on and that serves files: the
  upload under the fetch handle (`fetch_id_taken` on our own complete file: already there). Else the answerer's HTTPS
  relay. Neither: `cannot_place`.
- **The answer** goes back as an account copy sealed to the asker's account, so all its devices learn it. A node place
  carries no secret (the asker derives the handle); an HTTPS place carries the new share link. The asker keeps the
  place beside the message, never in its row: the reference, chat history and sent copies are untouched.
- **Groups.** Each member asks for itself. The answerer keeps one re-share per message (its node copy, or its HTTPS
  link until that expires) and answers later askers with it: a file is uploaded once per message, not once per asker.
- **Limits.** An asker asks once per message a day, unless the last offered place failed. An answering device makes at
  most 20 re-shares and 500 MB a day; past that it answers `busy` with a `retry_after`. Answers that reuse a re-share
  are free. No age bound: `gone` covers a plaintext no longer kept, and a new device reading old history is who asks.

## The notices

All three are system messages on the control lane (never in a chat stream, never stored as rows), `detail` JSON,
kept by the relay at the device-list tier (7 days: the asked device may be off for days). Their families accept them
up to that age (a named exception to the lane's one-hour clamp).

| `control_type` | To | `detail` |
|----------------|----|----------|
| `device_features` | our own account | `{ device, features }` — the sending device's peer id and its u32 bits |
| `file_ask` | the sender's account | `{ message_id, group_id?, content_hash, to_device, from_device, can: { https, nodes: [relay_id] } }` — `can.nodes`: node relays the asker is registered on and has a direct or punched link to now |
| `file_offer` | the asker's account | `{ message_id, content_hash, result, relay_id?, url?, expires_at?, retry_after_s? }` — `result`: `node`, `url`, `gone`, `busy`, `cannot_place` |

`content_hash` travels as base64url without padding; `expires_at` is Unix ms.

## What a released app sees

- **The message:** the same attachment tail, byte for byte.
- **The card:** one more non-critical entry, skipped and kept.
- **The notices:** a lane message no bound family owns is discarded without a word (`RelayReceivePipeline`), and the
  rule never sends an ask to an account without feature 1. A released device of our own account gets
  `device_features` and drops it; its own bits stay unset, so the account has no feature: today's path.

## Cleanup

Every copy goes as the HTTPS one does today: a cancelled send, a delete for everyone, and the quota recovery (our oldest
sent files freed until a new one fits) cover node copies too, through `file-list` (its rows carry `fetch_id`, so a
sibling device derives the handle and finds the file) and `file-delete`. A node file lives until its keep time ends,
its uploader is revoked, or, on a priced relay, the uploader's paid time and admission end.

## Limitations

- **Node alone with the node and the sender both off** (above): the reader waits.
- **A replaced phone** answers nothing; the main device answers only from what it holds, so a file only the old phone
  kept is `gone`.
- **A reader with no direct or punched link to the node** and a sender with no HTTPS store: `cannot_place`.
- **An old main device** keeps its account without features: today's path for everyone sending to it.
- **Group members we hold no card of** are not asked about at the node: today's path for their files.
