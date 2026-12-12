#pragma once

#include "common/Error.h"
#include "core/crypto/CryptoTypes.h"
#include "live/LiveIds.h"
#include "live/LiveSignal.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <variant>
#include <vector>
#include "live/types/Names.h"

namespace pp::live {

/**
 * Live's signals inside the session (live-products LP002): the data channel reserved for them (a product's own are
 * 0–14), the bytes of one signal, and its sender's signature. Pure. DESIGN § Signals inside the session has the layout
 * and its arithmetic.
 *
 * One message: `[kind u8][number u32][to: u8 length, participant id][body: u16 length, the signal's fields][signature]`,
 * little-endian; strings in a body are a u8 length and the bytes. The signature (ML-DSA-65, the sender's device key)
 * is over `live-signal|<session id>|` and the message before it.
 */
inline constexpr uint8_t kLiveSignalChannel = 15;
/** A signal's body at most: 4096 (a data message) − 3309 (the signature) − 59 (the fixed fields, the longest id). */
inline constexpr size_t kLiveSignalBodyMax = 728;
inline constexpr size_t kLiveSignalSignatureBytes = 3309;
/** At most this many entries in a seat trouble's reachable list; an address (a multiaddr) at most this long. */
inline constexpr size_t kLiveSignalAddrsMax = 4;
inline constexpr size_t kLiveSignalAddrMax = 128;
/** A seat trouble's error words at most (longer ones are cut), so its largest body fits. */
inline constexpr size_t kLiveSignalErrorMax = 64;
/** A joiner's note at most (JoinAsk): the product's own bytes, opaque to live. */
inline constexpr size_t kLiveJoinNoteMax = 256;
/** An identity key in band: an ML-DSA-65 public key. */
inline constexpr size_t kLiveIdentityKeyBytes = 1952;

/**
 * The kinds that travel in band (a punch and "gave up reaching" are pair signals: not in band, open question 2). A
 * join ask and a join refusal are in band only (a product with a control lane admits by its own roster); an identity
 * key is the one unsigned message, with its own layout (EncodeLiveIdentityKey).
 */
enum class LiveSignalKind : uint8_t {
  SeatNotice = 1,
  SeatTrouble = 2,
  SeatRefused = 3,
  KeyframeWanted = 4,
  Caps = 5,
  JoinAsk = 6,
  JoinRefused = 7,
  IdentityKey = 8,
};

/**
 * A joiner the session's link did not name asks to be admitted (live-products, joining in band): its first signed
 * message, after its identity key. `note` is the product's (its lobby's word, say), at most kLiveJoinNoteMax bytes.
 */
struct LiveJoinAsk {
  ByteVector note;
  bool operator==(const LiveJoinAsk&) const = default;
};
/** The sender's product refused the joiner it is addressed to; the joiner may not ask again in the session. */
struct LiveJoinRefused {
  /** For the joiner's logs (cut to kLiveSignalErrorMax bytes). */
  std::string reason;
  bool operator==(const LiveJoinRefused&) const = default;
};
/** What a signed in-band message carries: one of live's signals, or one of joining's own. */
using LiveInBandBody = std::variant<LiveSignal, LiveJoinAsk, LiveJoinRefused>;

/** The in-band kind of `signal`; none: it does not travel in band. */
std::optional<LiveSignalKind> InBandKindOf(const LiveSignal& signal);
std::optional<LiveSignalKind> InBandKindOf(const LiveInBandBody& body);
/** How long the data track keeps a message of `kind` for a member that missed it (its lifetime). */
uint16_t LiveSignalLifetimeMs(LiveSignalKind kind);
/** The body's name, for logs (a signal's own, "join_ask", "join_refused"). */
const char* LiveInBandBodyName(const LiveInBandBody& body);

/** One signed message as it travels in band. */
struct LiveInBandSignal {
  /** The sender's number for its kind (a reader takes only a number above the last it took). */
  uint32_t number = 0;
  /** Whom it is for (empty: everyone in the session). */
  LiveParticipantId to;
  LiveInBandBody body;
};

/** `signal` as the bytes its signature covers (the message without the signature); an error over the caps. */
Roe<std::vector<uint8_t>> EncodeLiveSignalUnsigned(const LiveInBandSignal& signal);
/** What the signature of a message of session `session` covers. */
std::vector<uint8_t> LiveSignalSignedBytes(const LiveSessionId& session, std::span<const uint8_t> unsigned_message);

/** One message read: its signal, the bytes the signature covers, and the signature. */
struct LiveSignalRead {
  LiveInBandSignal signal;
  std::span<const uint8_t> unsigned_message;
  std::span<const uint8_t> signature;
};
/** `message` read; an error when it is not a well-formed signal (truncated, a kind not in band, a bad length). */
Roe<LiveSignalRead> DecodeLiveSignal(std::span<const uint8_t> message);

/** The whole message: `unsigned_message` signed by `secret_key` (the sender's ML-DSA-65 device key) for `session`. */
Roe<std::vector<uint8_t>> SignLiveSignal(const LiveSessionId& session, const ByteVector& secret_key,
                                         std::vector<uint8_t> unsigned_message);
/** Whether `read`'s signature is `public_key`'s for `session`. */
bool VerifyLiveSignal(const LiveSessionId& session, const ByteVector& public_key, const LiveSignalRead& read);

/**
 * A joiner's identity key (joining in band), unsigned: `[kind u8 = 8][id: u8 length, participant id][key: u16 length,
 * the ML-DSA-65 public key]`. The signed messages that follow bind it: a reader holds it only for the stream computed
 * from the id, and takes it once the joiner's JoinAsk verifies with it.
 */
struct LiveIdentityKey {
  LiveParticipantId id;
  ByteVector public_key;
  bool operator==(const LiveIdentityKey&) const = default;
};
/** Whether `message` is an identity key (its kind byte), not a signed message. */
bool IsLiveIdentityKeyMessage(std::span<const uint8_t> message);
Roe<std::vector<uint8_t>> EncodeLiveIdentityKey(const LiveIdentityKey& key);
/** `message` read; an error when it is not a well-formed identity key (a key not kLiveIdentityKeyBytes long). */
Roe<LiveIdentityKey> DecodeLiveIdentityKey(std::span<const uint8_t> message);

} // namespace pp::live
