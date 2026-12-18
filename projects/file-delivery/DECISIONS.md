# File delivery — decisions

Prefix **FD**. Status in [CURRENT_STATE.md](CURRENT_STATE.md); the design in [DESIGN.md](DESIGN.md).

---

## FD001 — Reference version 2, sent only to readers who read it

**Date:** 2026-12-18
**Status:** Accepted (Hongwei, 2026-12-18). The new wire version, sent only when every reader's devices understand it.
**Decision:** The attachment tail gains sub_version 2 ([DESIGN § The reference, version 2](DESIGN.md#the-reference-version-2)):
the seal scheme (1 = today's), the key and the seal's parameters, the plaintext's fields as today, the store's
`blob_id` and length, a hint of the node relays the sender put the blob on, the HTTPS link, and an extension area
last. It is sent only
when every device of every recipient account and of our own account has feature 0; otherwise version 1, exactly as
today.
**Rationale:** Version 1 cannot grow: its decoder refuses bytes after its last field. A version that names its seal and
ends with an extension area is the last break this reference needs: chunked sealing is a new seal value, and anything
else an entry. The places travel in the reference because the sender knows them; a reader then asks no relay on its
own (FD011).
**Rejected:** deriving a handle from the key (an extra construction, and a reader would ask every shared relay);
sending version 2 to a reader with an older device because a newer app would read it later.

## FD002 — What a device can do is on the card, per device

**Date:** 2026-12-18
**Status:** Accepted (Hongwei, 2026-12-18). The entry's bytes are core's to build ([DESIGN § The device_features entry](DESIGN.md#the-device_features-entry)).
**Decision:** A non-critical card entry `device_features` (type 0x0007) holds a u32 of feature bits for each device on
the card, in the card's device order. An account has a feature only when every device on its newest card has the bit.
Bit 0: reads reference version 2 and fetches blobs by id. Bit 1: speaks the file ask.
**Rationale:** One flag for the account would claim for an old device beside a new one. Bits per device make the claim
true by construction, and the next feature costs a bit, not an entry.

## FD003 — The main device writes the entry from what each device says

**Date:** 2026-12-18
**Status:** Accepted (Hongwei, 2026-12-18).
**Decision:** The card's issuer sets its own bits, and every other device's from that device's `device_features` lane
notice (an account copy, signed by the device); it re-issues the card when the entry changes. A device sends the notice
when its bits differ from what the newest card says for it, so a newly linked device sends it once the card lists it
(until then its bits read as 0). The link handshake is unchanged: no wire change against released apps.
**Consequence:** An issuer that does not know the entry writes none, and its account has no features: version 1.

## FD004 — The sender's rule

**Date:** 2026-12-18
**Status:** Accepted (Hongwei, 2026-12-18), without the alternative.
**Decision:** Version 2 when everyone reads it (FD001). Its holder is a node relay we and every recipient are registered
on that serves. **Node alone** when every recipient account also has feature 1, its `delivery` is `first`, and the
node's `reach` is `direct`, checked within the hour; otherwise **node and HTTPS**. No holder: the HTTPS copy alone. A
sender with no HTTPS file store sends the node alone. The sender holds the blob 30 days, or the provider's longest if
shorter. The holder must have room for the blob (`max_blob_bytes`, our quota); a refusal is a node failure.
**The one case worse than today:** node alone, the node off when a reader fetches and the sender's devices off too. The
reader waits; the file ask is the recovery.
**Rejected:** keeping the HTTPS copy whenever the sender has a store (node alone only without one).

## FD005 — The fetch ladder

**Date:** 2026-12-18
**Status:** Accepted (Hongwei, 2026-12-18).
**Decision:** A copy on the device; the sender's device (≤ 4 MiB or no other place); each holder in order, on a direct
or punched link, first answer within about 2 s, chunks checked against the blob's tree as they arrive and resumed from
the chunks still wanted; a miss, a refusal or a stall goes on; `url`; places a file offer gave; on the person's request a file ask. Every source's bytes must
hash to `blob_id` and open with the key.
**Rationale:** Racing a holder with `url` spends one of the HTTPS copy's ten downloads and fetches the file twice.

## FD006 — The file ask

**Date:** 2026-12-18
**Status:** Accepted (Hongwei, 2026-12-18).
**Decision:** A reader who cannot get a file asks the sender's account on the control lane (`file_ask`), only on the
person's request and only when the sender's account has feature 1. The answering device re-seals the plaintext from
its content store with the reference's own key and parameters (the same bytes, the same `blob_id`), holds it on a node
in the ask's `can` (uploading only if the node lacks it) or else on its HTTPS relay, and answers `file_offer` sealed to
the asker's account. One re-share per message serves every asker.
**Rationale:** The reference stays valid, and it recovers what is lost today: an HTTPS copy past its 7 days or its
downloads.
**Rejected:** asks and offers in the chat stream (rows nobody reads); an automatic ask (it spends the sender's uplink for
files nobody opens); asking a sender without feature 1 (its lane drops the ask, and "asked" with no answer is worse
than "no longer available").

## FD007 — Who answers

**Date:** 2026-12-18
**Status:** Accepted (Hongwei, 2026-12-18).
**Decision:** The device that sent the message (`to_device`). When it is no longer on the account's newest device list,
the main device answers from what it holds; no other device does.
**Rationale:** One answerer, chosen by a rule every device can check alone, so a file is never re-shared twice. A
replaced phone is common; the main device is the one other device that can be named without coordination.

## FD008 — Limits on the ask

**Date:** 2026-12-18
**Status:** Accepted (Hongwei, 2026-12-18).
**Decision:** An asker asks once per message a day unless the offered place failed. An answering device makes at most
20 re-shares and 500 MB a day (`busy` with `retry_after` past that); answers reusing a re-share are free. No age bound:
`gone` covers a plaintext no longer kept.

## FD009 — The notices live a week

**Date:** 2026-12-18
**Status:** Accepted (Hongwei, 2026-12-18).
**Decision:** `device_features`, `file_ask` and `file_offer` are kept by the relay at the device-list tier (7 days), and
their families accept them up to that age: a named exception to the lane's one-hour clamp. The asked device may be off
for days.

## FD010 — Cleanup drops our holds

**Date:** 2026-12-18
**Status:** Accepted (Hongwei, 2026-12-18).
**Decision:** A cancelled send, a delete for everyone and the quota recovery drop our holds by `blob_id` as they delete
the HTTPS copy; any device of ours reads the id from the row. A blob goes when its last hold ends.

## FD011 — `holders` is a hint; the sender alone holds

**Date:** 2026-12-18
**Status:** Accepted (Hongwei, 2026-12-18). Agreed with the store's contract (pp-specs STORE.md).
**Decision:** The reference's identity is `blob_id`. `holders` says where the sender put the blob when it sent: a reader
tries those first and asks no other relay on its own. A place learned later (a file offer, anything the app knows) is
as good as a listed one, since every source is checked against `blob_id`. An empty `holders` with a `url` is valid. A
hold counts in full against its own account's quota; for a group message the sender alone holds, and a reader holds
only if it chooses to keep the file.
**Rationale:** A list of places goes stale; an id does not. Asking every shared relay would tell them all a reader
looked for a file.
