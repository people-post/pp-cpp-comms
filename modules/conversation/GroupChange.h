#pragma once

#include "core/people/AccountCard.h"
#include "core/crypto/CryptoTypes.h"
#include "common/Error.h"
#include "common/ExtArea.h"
#include "common/Value.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include "conversation/types/Names.h"

namespace pp::conversation {

/** What a change does to the roster. */
enum class GroupChangeKind : uint8_t { Add, Leave, Remove, Rename, LinkAdd, LinkRevoke };

/**
 * A roster change a member or admin signs on top of the owner's statement: signed by the signing **device**, checked
 * against the signer's account card. Which body fields a kind carries:
 *
 * | kind          | body                                                                       |
 * |---------------|----------------------------------------------------------------------------|
 * | `add`         | `member`, `invite_nonce` or `link_id`; a re-admit also `readmits`          |
 * | `leave`       | `adds` (the signer's adds it saw), `keeps` (the signer's unfolded changes) |
 * | `remove`      | `member`, `adds` (that member's adds it saw), `keeps` (the member's changes) |
 * | `rename`      | `title`, `title_version`                                                   |
 * | `link_add`    | `link_id`, `secret_hash`, `expires_at`, `max_uses` (0: no limit)           |
 * | `link_revoke` | `link_id`                                                                  |
 *
 * Fields a kind does not carry are left empty; a change carrying one does not pass CheckShape. Roster change v2: JSON
 * `change_version: 2`.
 */
struct GroupChange {
  std::string group_id;
  /** The statement epoch the signer held: display and diagnosis only (validity is R3, against the latest). */
  uint64_t base_epoch = 0;
  /** The signer's account id. */
  std::string signer;
  /** The PeerId of the device that signed it; must be on the signer's card. */
  std::string signer_device;
  /** When it was signed (ms), by the signer's clock: display only. */
  int64_t at = 0;
  GroupChangeKind kind = GroupChangeKind::Add;

  std::string member;
  std::string invite_nonce;
  std::string link_id;
  /** A re-admit: the id of the removal it lifts (R2). */
  std::string readmits;
  /** Change ids; sorted in the signed bytes. */
  std::vector<std::string> adds;
  std::vector<std::string> keeps;
  std::string title;
  uint64_t title_version = 0;
  std::string secret_hash;
  int64_t expires_at = 0;
  uint64_t max_uses = 0;

  /** The signer's account card, carried when the receiver may lack it (not signed: it proves itself). */
  std::optional<AccountCard> signer_card;
  /** The signing device key's typed signature over SignBytes, base64. */
  std::string signature_b64;
  /** The signed extension area (`ext_b64`): none is defined at release 1; a received change keeps its entries. */
  pp::ExtArea ext;
  /** Not on the wire: when this device first held it (Unix ms, our clock). 0: it is not held yet. */
  int64_t taken_at = 0;

  bool operator==(const GroupChange&) const = default;
};

/** Signs bytes with this device's key (base64 out, a bare ML-DSA-65 signature or a typed one), as a device signs its envelopes. */
using GroupDeviceSign = std::function<Roe<std::string>(const ByteVector&)>;

namespace group_change {

/** At most this many ids in `adds` or `keeps`. */
inline constexpr size_t kMaxNamedChanges = 256;
/** A rename's title, in bytes. */
inline constexpr size_t kMaxTitleBytes = 256;
/**
 * A PeerId's text, an invite's nonce, a link's id, a hash, a change id, or a group's id after its `group:`, in bytes: a
 * hash in hex is the longest. Each is letters, digits, `-` and `_`.
 */
inline constexpr size_t kMaxIdBytes = 64;
/** What a device signs of a change, in bytes: two full lists of ids and a full extension area, and room to spare. */
inline constexpr size_t kMaxSignedBytes = 40 * 1024;
/**
 * The card a change carries, in bytes: its texts, its extension area, and 64 more for each device and relay it lists. Five
 * devices, four relays and a full area fit.
 */
inline constexpr size_t kMaxCarriedCardBytes = 48 * 1024;
/** A change's signature as base64 of a typed one: ML-DSA-65's takes 4,416. */
inline constexpr size_t kMaxSignatureChars = 8 * 1024;

/**
 * When the link of a `link_add` ends here: the end its maker stated, and no later than the longest a link lives after
 * this device first held the change (7 days) and the skew; one not held yet is taken at `now_ms`.
 */
int64_t LinkEnd(const GroupChange& link_add, int64_t now_ms);

std::string KindToString(GroupChangeKind kind);
std::optional<GroupChangeKind> KindFromString(const std::string& value);

/** The change's version, outside (`change_version`) and inside (the byte after the domain): release 1's only one. */
inline constexpr uint8_t kChangeVersion = 2;

/**
 * The bytes the device signs: `"pp-browser:group-roster-change" 00 ‖ u8 2`, group, base epoch (u64), signer, signer
 * device, at (u64), kind, then the kind's body (the table on GroupChange), then the extension area. Strings are a u32
 * BE length then the bytes; integers u64 BE; id lists a u64 BE count then each id, sorted.
 */
ByteVector SignBytes(const GroupChange& change);

/** The change id: lowercase hex of BLAKE2b-256(SignBytes). Two copies of one change share it. */
std::string Id(const GroupChange& change);

/**
 * `id` may name an account in a group: `account:`, then 1 to 43 characters of base64url, as many as an account id has.
 * Not that such an account exists, nor that it is a whole id (32 bytes).
 */
bool NamesAnAccount(std::string_view id);
/** `id` has the form of a link's id, a hash or a change's id (kMaxIdBytes). */
bool IsAnId(std::string_view id);

/**
 * Well formed for its kind: required fields set, foreign fields empty, no repeated ids; each id of its form, accounts named
 * as accounts (NamesAnAccount), and the title, the signature, the card carried and the whole change within the bounds above. A change that
 * is not is refused as a forged one is, and one held from before is dropped.
 */
Roe<void> CheckShape(const GroupChange& change);

/** Fill `signature_b64` with `sign` over SignBytes (the signer and device already set); checks the shape first. */
Roe<GroupChange> Sign(GroupChange change, const GroupDeviceSign& sign);

/**
 * The change verifies against `card`: the card proves itself (VerifyAccountCard at `now_ms`) for the signer's
 * account (its account id derives from the card's account key), lists the signing device, and that device's
 * signing key verifies the signature (VerifyDeviceSignature).
 */
Roe<void> Verify(const GroupChange& change, const AccountCard& card, int64_t now_ms);
/**
 * Steps 3–5 of the receiver's order against `device` (a card entry already proved for the signer): the key's and the
 * signature's algorithm ids (unknown: `AppError::NewerFormat`), the signature (a forgery otherwise), an unknown
 * critical entry (NewerFormat).
 */
Roe<void> VerifyDeviceSignature(const GroupChange& change, const AccountCardDevice& device);

Object ToJson(const GroupChange& change);
/**
 * Steps 1–3 of the receiver's order: `change_version` first (missing or older: refused; newer:
 * `AppError::NewerFormat`, nothing else read), the fields and the area (a kind this build does not know is
 * NewerFormat: its body, and so its signed bytes, are a newer app's), the signature's algorithm id.
 */
Roe<GroupChange> FromJson(const Object& json);

/**
 * The changes hash: lowercase hex of BLAKE2b-256 over the tag `pp-browser:group-changes-v1`, the count (u64 BE) and the
 * sorted, distinct ids (each u32 BE length then bytes) of the unfolded changes a device holds. Order-free.
 */
std::string ChangesHash(std::vector<std::string> ids);

} // namespace group_change

} // namespace pp::conversation
