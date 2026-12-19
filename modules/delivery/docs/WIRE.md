# delivery — wire forms

The byte forms delivery's codecs own. The rest of the ChatPayload layout is still the app's WIRE_SCHEMAS § ChatPayload
until the docs pass moves it here; this page holds the attachment reference, whose version 2 starts here.

## The attachment reference

A ChatPayload of `content_type` 5 (attachment): `payload_version` u8 `1`, `content_type` u8 `5`, `text` LenUtf8, then
the tail below. LenUtf8 and LenBytes are a u64 BE length and the bytes; integers are big-endian. Code:
`delivery/ChatPayloadCodec.*`; the fields' type is `content/types/ContentRef.h`.

### Version 1

| Field | Encoding | |
|-------|----------|-|
| `sub_version` | u8 = **1** | |
| `url` | LenUtf8 | the HTTPS copy's share link, or empty (a file that went peer-direct only) |
| `mime` | LenUtf8 | |
| `filename` | LenUtf8 | |
| `byte_length` | u64 | the plaintext's size |
| `content_hash` | LenBytes | BLAKE2b-256 of the plaintext (32) |
| `content_key` | LenBytes | the file's key (32) |
| `blob_nonce` | LenBytes | the XChaCha20-Poly1305 nonce (24) |

Then the payload's exact end.

### Version 2

Sent only when every device of every reader, and of the sender's own account, reads it (projects/file-delivery FD001;
the card's `device_features` bit 0).

| Field | Encoding | |
|-------|----------|-|
| `sub_version` | u8 = **2** | |
| `seal` | u8 | how the file is sealed: **1** = one XChaCha20-Poly1305 over the whole file |
| `seal_key` | LenBytes | the file's key (seal 1: 32 bytes) |
| `seal_params` | LenBytes | what the seal needs besides the key (seal 1: the 24-byte nonce) |
| `mime` | LenUtf8 | |
| `filename` | LenUtf8 | |
| `byte_length` | u64 | the plaintext's size |
| `content_hash` | LenBytes | BLAKE2b-256 of the plaintext (32) |
| `blob_id` | LenBytes | the sealed bytes' id in a store: its scheme byte, then the hash (scheme `01`: 33 bytes; pp-specs `contracts/relay/STORE.md` § The blob id) |
| `blob_length` | u64 | the sealed bytes' size: the length bound into `blob_id` |
| `holders` | u8 n ‖ n × 32 bytes | a hint: the node relays the sender put the blob on when it sent, by relay id, in the order to try; 0 ≤ n ≤ 4 |
| `url` | LenUtf8 | the HTTPS copy's share link, or empty |
| `ext` | LenBytes of entries | the extension area (common `ExtArea`: u64 BE length, then entries u16 type ‖ u32 length ‖ value, sorted, bit 15 critical) |

Then the payload's exact end.

A reader checks in this order:

1. **Structure.** A length past the end, `n` over 4, an `ext` that is not a valid area, bytes after it, or a `blob_id`
   that is empty or of scheme `00`: the payload is malformed and refused.
2. **Newer than this app.** A `seal` it does not know, a `blob_id` scheme it does not know, or an unknown **critical**
   `ext` entry: the message is kept as received and shown as a newer app's ("update to view"), as a higher
   `sub_version` is. Nothing is fetched.
3. A scheme-`01` `blob_id` that is not 33 bytes is malformed. Unknown non-critical entries are kept and written back.

`ext` types come from the one registry every signed object's extension types share (pp-specs CARD_ENTRIES.md); none is
defined for the reference yet.

**The local row** keeps the reference as JSON (`payload_json`), never on the wire: version 1's fields, and for version 2
also `version` 2, `blob_id` in its text form (`blob:` + base64url), `blob_length`, `holders` as `relay:` ids and
`ext_b64` (the entries, standard base64) when there are any.
