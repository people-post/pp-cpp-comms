# File delivery — design

Decisions in [DECISIONS.md](DECISIONS.md); the store's side in [pp-specs STORE.md](https://github.com/people-post/pp-specs/blob/main/contracts/relay/STORE.md):
immutable opaque blobs, each named by a tree hash of its bytes, kept by holds that each have a lifetime and
a read rule. Messaging is the store's first use.

## Today's path

- **Sealing.** The sender's app seals each file once (`content/AttachmentContentCipher`): XChaCha20-Poly1305 under a
  fresh 32-byte key, one AEAD over the whole file. The ciphertext is staged (`OutgoingAttachmentStore`) until the
  message is sent; the plaintext of every sent file is kept in the profile's content store (`CopyAttachmentPlaintext`).
- **The reference** is the ChatPayload attachment tail, sub_version 1: `url`, `mime`, `filename`, `byte_length`,
  `content_hash`, `content_key`, `blob_nonce`. Its decoder reads exactly those fields and refuses anything after them;
  a higher sub_version is kept as received and shown "Update the app to view this message".
- **Copies.** A small file in a 1:1 chat (≤ 4 MiB) is pushed to the reader's device; after a 1 s head start the upload to
  the sender's HTTPS relay starts beside it, and the first to deliver sends the message. Anything else goes to the HTTPS
  relay: a share link that lasts 7 days and 10 downloads.
- **Fetching.** A copy on the device, then the sender's device (a file ≤ 4 MiB or with no `url`), then `url`. One whole
  GET, no ranges, no resume.

## The reference, version 2

The ChatPayload attachment tail at sub_version 2 ([FD001](DECISIONS.md#fd001--reference-version-2-sent-only-to-readers-who-read-it)).
After `payload_version` (1), `content_type` (5) and `text`:

| Field | Encoding | |
|-------|----------|-|
| `sub_version` | `u8` = **2** | |
| `seal` | `u8` | how the file is sealed: **1** = one XChaCha20-Poly1305 over the whole file (today's) |
| `seal_key` | LenBytes | the file's key (seal 1: 32 bytes) |
| `seal_params` | LenBytes | what the seal needs besides the key (seal 1: the 24-byte nonce) |
| `mime` | LenUtf8 | as sub_version 1 |
| `filename` | LenUtf8 | as sub_version 1 |
| `byte_length` | `u64` BE | the plaintext's size |
| `content_hash` | LenBytes | BLAKE2b-256 of the plaintext (32): this device's own store and checks, as today |
| `blob_id` | LenBytes | the store's id of the sealed bytes, in STORE.md's binary form: its scheme byte, then the hash (scheme `01`: 33 bytes) |
| `blob_length` | `u64` BE | the sealed bytes' size: the length bound into `blob_id` |
| `holders` | `u8` n ‖ n × 32 bytes | a hint: the node relays the sender put the blob on when it sent, by relay id, in the order to try; 0 ≤ n ≤ 4 |
| `url` | LenUtf8 | the HTTPS copy's share link, or empty |
| `ext` | extension area | the signed-extension area form (`u64` BE length, then entries `u16` type ‖ `u32` length ‖ value, sorted, bit 15 = critical), last |

Then the payload's exact end, as for every tail.

- **A reader that does not know `seal`** or `blob_id`'s scheme byte, or meets an unknown **critical** `ext` entry, keeps
  the row as received and shows it as a newer app's message (as a higher sub_version is today); it fetches nothing. An unknown non-critical
  entry is kept and ignored. Anything malformed (a length past the end, `n` over 4, bytes after `ext`) is refused as a
  malformed tail, as today.
- **`ext` types** come from the one registry every signed object's extension types share; none is defined yet.
- **Sealing in chunks** (large or streamed files) is a later `seal` value with its own `seal_params`: no other change.
- **The blob's identity is `blob_id`; `holders` is a hint.** It says where the sender put the blob when it sent, so a
  reader goes there first. A reader asks no other relay on its own: asking every relay it shares with the sender would
  tell them all it looked for a file. A place learned later (a file offer, or anything the app knows) is as good as a
  listed one: the bytes are checked against `blob_id` wherever they come from. An empty `holders` with a `url` is a
  valid reference; so is one with neither, as a version 1 reference with no `url` is today (the pushed copy and the
  sender's device are the places).
- **`blob_length`** is what a reader checks the id and the last chunk against, and knows before it fetches (progress,
  room). A source that gives another length does not have this blob. The sealed bytes are never empty (seal 1 adds a
  16-byte tag), so the store's refusal of a length of 0 never applies.
- **Every source is checked the same way:** the bytes, from a holder, the HTTPS link, the sender's device or a pushed
  copy, must hash to `blob_id` and open with `seal_key`. A copy the store did not hold is checked too.
- **Its normative home**, once accepted: `modules/delivery/docs/WIRE.md` (the ChatPayload codec is `delivery`'s), where
  the rest of the ChatPayload layout moves from the app's repository in the docs pass.

## The device_features entry

What an account's devices can do, per device, on the account card: a **non-critical** entry in the card's extension
area (a reader that does not know it skips and keeps it; the card's signature still verifies).

```
device_features   type 0x0007 (the one registry of extension types for every signed object: pp-specs CARD_ENTRIES.md)
value = u8 n ‖ n × u32 BE features
```

- **`n`** is the number of devices on the same card, and the i-th `features` belongs to the card's i-th device. An
  entry whose `n` is not the card's device count reads as no entry (a stale entry never claims for a new list).
- **Bits:** `0` reads reference version 2 and fetches blobs from a store by id; `1` speaks the file ask (asks, answers,
  keeps an offered place). Others are reserved: zero when written, ignored when read.
- **An account has feature k** when its newest card has the entry and every device's bit k is set.
- **Who writes it.** The device that issues the card (the main device). It sets its own bits directly, and every other
  device's from that device's `device_features` notice ([§ The notices](#the-notices)): a device sends one whenever
  the newest card states its bits wrongly, so a newly linked device sends it once the card lists it (its bits read as
  0 until then). The link handshake does not change. It re-issues and announces the card when the entry changes. A main device that does
  not know the entry never writes one: the account reads as having no feature, and everything goes as today.

## The sender's rule

For a message with a file, to recipients `R` (the 1:1 peer, or the group's members):

1. **Version 2 or today.** Version 2 when every account in `R`, and our own account (our other devices get sent copies),
   has feature 0. Otherwise version 1 exactly as today: the HTTPS copy, no node.
2. **The holder.** A node relay we hold a registration on, that every account in `R` lists in its card's `amp_relays`
   (a reader reads a blob there as a registered account), and whose `store-list` usage says: our `standing` is
   `active`; it is `serving` on our link; no `ends_at` is set; and it has room (`blob_length` ≤ `max_blob_bytes`, and
   within our `quota_bytes`). None: version 2 with the HTTPS copy alone (`holders` empty).
3. **Node alone** when also, for every account in `R`: feature 1 (it can ask, so a lost copy has a way back); `delivery`
   is `first`; and the holder's usage says `reach` = `direct`, checked within the last hour and no more than 5 minutes
   ahead of our clock (`unknown` reads as `punch_only`). Otherwise **node and HTTPS**.
4. **A sender with no HTTPS file store** sends the node alone whenever 2 found a holder.

The one case worse than today: node alone, the node off (or unreachable from the reader's network) when a reader
fetches, and every one of the sender's devices off too. Today the HTTPS copy waits 7 days whoever is offline; here the
reader waits, and the file ask is the recovery. Keeping the HTTPS copy whenever the sender has a store was weighed and
rejected ([FD004](DECISIONS.md#fd004--the-senders-rule)).

**Uploads.** The chosen copies upload side by side; the small 1:1 direct push races as today. Node and HTTPS: the
message goes when the HTTPS upload has ended and the node's has ended or had its grace (HTTPS's end + max(5 s, 25 % of
HTTPS's time)); a node upload still running then is cancelled and its hold dropped, and the node is left out of
`holders`. A node failure: HTTPS at once. Node alone: the message goes when the node holds the blob; a failure falls to
HTTPS. A retryable HTTPS failure keeps the send staged, as today, with a finished node hold remembered in the staged
record. A blob the node already has (the same bytes: a resend, a re-share) needs no upload: `store-hold` answers `state`
`complete`. A refusal (`blob_too_large`, `quota_exceeded`, `pending_limit`, `read_only`, `not_registered`, `not_offered`,
`store_unavailable`) is a node failure; `relayed` is tried once more on a new link first. A chunk refused `bad_chunk`
means our own copy or id is wrong: the node is left out and the send goes on by HTTPS.

**The hold's lifetime.** The sender's `until` is 30 days from now, or the provider's `max_hold_s` if that is shorter. Readers come
back from a trip; past that the file ask brings a file back.

**Who pays.** A hold is per account and counts in full against each holder's quota (STORE.md § Holds). The sender alone
holds, for a group message too; a reader holds only if it chooses to keep the file ([§ Keeping a file,
later](#keeping-a-file-later)), and then pays for its own hold.

## Where a reference travels

- **Sent copies to our other devices** carry the same row: rule 1 counts our own account.
- **Chat history** serves the stored row. A device linked later with an older app, or a member who joins a group later
  with one, gets version 2 rows it keeps as received and reads once updated. The rule is checked when a message is
  sent; it cannot cover readers who come later.
- **A forward** reads the plaintext and sends it anew: a new key, a new blob, and a reference for the new audience
  (version 1 or 2 by rule 1).
- **A copy ask's answer and a heal** re-seal with the same key and nonce: the same bytes, the same `blob_id`.

## The fetch ladder

1. A copy already on the device.
2. The sender's device, for a file ≤ 4 MiB or one with no other place (as today).
3. Each of `holders`, in order, on a direct or punched link only, by a signed `get`: its first answer within about
   2 s, whose `byte_length` must be `blob_length`; then chunk by chunk, each checked against the blob's tree as it
   arrives, resuming with the chunks still wanted. `blob_not_found`, `blob_withheld`, `not_registered`, `read_limit`,
   `relay_upgrade_required`, `store_unavailable` (after one more try on a new link for `relayed`), a chunk that fails its
   check, or a stall (the store's 8 s between messages) goes on, keeping the chunks already checked. `blob_damaged`
   loses that chunk only: the others are still taken from this holder, and the missing ones from the next source. Never raced with
   `url`: that would spend one of the HTTPS copy's downloads and fetch the bytes twice.
4. `url`, checked against `blob_id` once it is whole.
5. Places a file offer gave for this message ([§ The file ask](#the-file-ask)), newest first, until they expire.
6. On the person's request, a file ask, when the sender's account has feature 1; else "no longer available".

## The file ask

A reader who cannot get a file asks the sender's device to put it where the reader can fetch it.

- **When.** Only on the person's request, after the ladder failed: it spends the sender's uplink.
- **Who may ask.** A reader of the message: the 1:1 peer account, or a current member of the message's group, from any
  of its devices. Checked by the answerer as `copy_ask` is: the asker's card, the group's roster.
- **To whom.** The sender's account, as an account copy on the control lane. Every device of it gets the ask; one
  answers: `to_device`, the device that sent the message. When `to_device` is no longer on the account's newest device
  list, the account's main device answers instead ([FD007](DECISIONS.md#fd007--who-answers)).
- **The bytes.** From the answering device's content store, re-sealed with the reference's own key and seal parameters:
  the same bytes, so the same `blob_id`, and the reference stays valid. No plaintext: `gone`.
- **Where.** A node relay in the ask's `can` that the answerer holds a registration on and that serves: a hold of ours
  on the blob, uploading only if the node does not have it. Else the answerer's HTTPS relay. Neither: `cannot_place`.
- **The answer** goes back as an account copy sealed to the asker's account, so all its devices learn it: a relay id for
  a node, a share link for HTTPS. The asker keeps the place beside the message, never in its row, until the offer's
  `expires_at` and no longer than such a place lives: 30 days for a node, 7 days for a share link, and 5 minutes for a
  clock that differs, from when it took the offer (pp-specs programs/outside-time, rule 2b). An offer that states no
  end, or one of 0 or less, is kept 7 days.
- **Groups.** Each member asks for itself; the answerer keeps one re-share per message and answers later askers with it.
- **Limits.** An asker asks once per message a day, unless the last offered place failed. An answering device makes at
  most 20 re-shares and 500 MB a day; past that it answers `busy` with a `retry_after`. Answers that reuse a re-share
  are free. No age bound: `gone` covers a plaintext no longer kept.
- **What the card shows.** A received file the fetch could not get carries its ask in the transcript
  (`TranscriptAttachmentView::ask`): whether "ask" is offered now, when this device asked, and the last answer that gave
  no place (`gone`, `busy` with its `retry_after`, `cannot_place`) until a place comes. It is read by the rule the ask
  goes by (`FileAskStandingOf`), whose reasons are the codes of the ask's error (`FileAskBlocked`: not a received file,
  the sender's app cannot answer, asked today), and the chat hears its messages-changed signal when the person asks and when a refusal
  comes for a file this device asked about. Both are this device's, in memory: our other devices do not show "asked"
  (they fetch when an offer gives a place), and a restart forgets it.

## The notices

All three are system messages on the control lane (never in a chat stream, never stored as rows), `detail` JSON,
kept by the relay at the device-list tier (7 days: the asked device may be off for days). Their families accept them
up to that age (a named exception to the lane's one-hour clamp).

| `control_type` | To | `detail` |
|----------------|----|----------|
| `device_features` | our own account | `{ device, features }` — the sending device's peer id and its u32 bits |
| `file_ask` | the sender's account | `{ message_id, group_id?, blob_id, to_device, from_device, can: { https, nodes: [relay_id] } }` — `can.nodes`: node relays the asker is registered on and has a direct or punched link to now |
| `file_offer` | the asker's account | `{ message_id, blob_id, result, relay_id?, url?, expires_at?, retry_after_s? }` — `result`: `node`, `url`, `gone`, `busy`, `cannot_place` |

`blob_id` travels in STORE.md's text form (`blob:` and base64url without padding); `expires_at` is Unix ms. A version 1 message is asked about by its
`content_hash` in place of `blob_id`, and offered an HTTPS place only.

## What a released app sees

- **Version 2 is never sent to it** (rule 1). A version 2 row that reaches one later (history, a device linked later) is
  kept as received and shown "Update the app to view this message".
- **The card:** one more non-critical entry, skipped and kept.
- **The notices:** a lane message no bound family owns is discarded without a word (`RelayReceivePipeline`). A released
  device of our own account drops `device_features`; its bits stay unset, so the account has no feature: today's path.

## Keeping a file, later

A reader that wants to keep a file longer adds a hold of its own on the same `blob_id` at a relay it is registered on
(the bytes it fetched, or re-sealed from its plaintext with the same key and parameters, give the same id). Nothing in
version 2 or the store blocks it; it is not designed here.

## Cleanup

A cancelled send, a delete for everyone and the quota recovery drop our holds as they delete the HTTPS copy today: by
`blob_id` (`store-release`), which every device of ours reads from the row; an upload not finished is released the same
way. A blob goes when its last hold ends: a reader that chose to keep it holds it on.

## Limitations

- **Node alone with the node and the sender both off** (above): the reader waits.
- **A mixed audience** (any device of any reader, or of ours, without feature 0) does not use the node at all.
- **Readers who come later with an older app** see "update to view" for version 2 rows until they update.
- **A replaced phone** answers nothing; the main device answers only from what it holds.
- **A reader with no direct or punched link to the holder** and a sender with no HTTPS store: `cannot_place`.
- **An old main device** keeps its account without features: version 1 for everyone sending to it.
