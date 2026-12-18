# File delivery — decisions

Prefix **FD**. Status in [CURRENT_STATE.md](CURRENT_STATE.md); the design in [DESIGN.md](DESIGN.md).

---

## FD001 — The reference never changes

**Date:** 2026-12-18
**Status:** Proposed.
**Decision:** The message's attachment tail stays sub_version 1, byte for byte. A node copy is found by the fetch handle
both ends derive from `content_key` (pp-specs FILES.md § The fetch handle); a place offered later travels in a file
offer and is kept beside the message, never in its row.
**Rationale:** The tail's decoder refuses bytes after its last field, and a higher sub_version shows "Update the app to
view this message" on released apps. Deriving from the key adds nothing to the message; deriving from `content_hash`
would collide for the same file sent twice and let a relay recognise a file it knows.

## FD002 — What a device can do is on the card, per device

**Date:** 2026-12-18
**Status:** Proposed. The entry's bytes are core's to build ([DESIGN § The device_features entry](DESIGN.md#the-device_features-entry)).
**Decision:** A non-critical card entry `device_features` (type 0x0007) holds a u32 of feature bits for each device on the card, in
the card's device order. An account has a feature only when every device on its newest card has the bit. Bit 0: reads
node files by the fetch handle. Bit 1: speaks the file ask.
**Rationale:** One flag for the account would claim for an old device beside a new one. Bits per device make the claim
true by construction, and the next feature costs a bit, not an entry.

## FD003 — The main device writes the entry from what each device says

**Date:** 2026-12-18
**Status:** Proposed.
**Decision:** The card's issuer sets its own bits, takes a linked device's at the link exchange, and a later change from
that device's `device_features` lane notice (an account copy, signed by the device); it re-issues the card when the
entry changes. A device sends the notice when its bits differ from what the newest card says for it.
**Consequence:** An issuer that does not know the entry writes none, and its account has no features: today's path.

## FD004 — The sender's rule

**Date:** 2026-12-18
**Status:** Proposed. The alternative below is Hongwei's choice.
**Decision:** A file goes through a node relay the sender and every recipient are registered on, when that node serves
files. **Alone** when every recipient account has features 0 and 1, its card's `delivery` is `first`, and the node's
`reach` is `direct` and checked within the hour; otherwise **with the HTTPS copy beside it**. A sender with no HTTPS
file store sends the node alone. No shared node, or a node that does not serve: today's path.
**The one case worse than today:** node alone, the node off when a reader fetches and the sender's devices off too.
The reader waits for either; the file ask is the recovery. **Alternative:** keep the HTTPS copy whenever the sender
has a store (node alone only without one) — one condition added to the rule.

## FD005 — The fetch ladder

**Date:** 2026-12-18
**Status:** Proposed.
**Decision:** A copy on the device; the sender's device (≤ 4 MiB or no `url`); each node relay shared with the sender,
by the fetch handle, on a direct or punched link, first answer within about 2 s, never raced with `url`; `url`; places
a file offer gave; on the person's request a file ask. Every source's bytes are checked against the reference.
**Rationale:** Racing the node with `url` spends one of the HTTPS copy's ten downloads and fetches the file twice.

## FD006 — The file ask

**Date:** 2026-12-18
**Status:** Proposed.
**Decision:** A reader who cannot get a file asks the sender's account on the control lane (`file_ask`), only on the
person's request and only when the sender's account has feature 1. The answering device re-seals the plaintext from
its content store with the reference's own key and nonce, puts it on a node in the ask's `can` or else its HTTPS relay,
and answers `file_offer` sealed to the asker's account. One re-share per message serves every asker.
**Rationale:** The same key and nonce give the same bytes, so the reference, its hash and the fetch handle stay valid.
It also recovers what is lost today: an HTTPS copy past its 7 days or its downloads.
**Rejected:** asks and offers in the chat stream (rows nobody reads); an automatic ask (it spends the sender's uplink
for files nobody opens); asking a sender without feature 1 (its lane drops the ask, and "asked" with no answer is
worse than "no longer available").

## FD007 — Who answers

**Date:** 2026-12-18
**Status:** Proposed.
**Decision:** The device that sent the message (`to_device`). When it is no longer on the account's newest device list,
the main device answers from what it holds; no other device does.
**Rationale:** One answerer, chosen by a rule every device can check alone, so a file is never re-shared twice. A
replaced phone is common; the main device is the one other device that can be named without coordination.

## FD008 — Limits on the ask

**Date:** 2026-12-18
**Status:** Proposed.
**Decision:** An asker asks once per message a day unless the offered place failed. An answering device makes at most
20 re-shares and 500 MB a day (`busy` with `retry_after` past that); answers reusing a re-share are free. No age bound:
`gone` covers a plaintext no longer kept.

## FD009 — The notices live a week

**Date:** 2026-12-18
**Status:** Proposed.
**Decision:** `device_features`, `file_ask` and `file_offer` are kept by the relay at the device-list tier (7 days), and
their families accept them up to that age: a named exception to the lane's one-hour clamp. The asked device may be off
for days.

## FD010 — Cleanup covers every copy

**Date:** 2026-12-18
**Status:** Proposed.
**Decision:** A cancelled send, a delete for everyone and the quota recovery delete node copies as they delete the HTTPS
one, through `file-list` (rows carry `fetch_id`) and `file-delete`; a sibling device derives the handle from the key it
holds.
