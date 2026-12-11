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

/** The kinds that travel in band (a punch and "gave up reaching" are pair signals: not in band, open question 2). */
enum class LiveSignalKind : uint8_t {
  SeatNotice = 1,
  SeatTrouble = 2,
  SeatRefused = 3,
  KeyframeWanted = 4,
  Caps = 5,
};

/** The in-band kind of `signal`; none: it does not travel in band. */
std::optional<LiveSignalKind> InBandKindOf(const LiveSignal& signal);
/** How long the data track keeps a signal of `kind` for a member that missed it (its lifetime). */
uint16_t LiveSignalLifetimeMs(LiveSignalKind kind);

/** One signal as it travels in band. */
struct LiveInBandSignal {
  /** The sender's number for its kind (a reader takes only a number above the last it took). */
  uint32_t number = 0;
  /** Whom it is for (empty: everyone in the session). */
  LiveParticipantId to;
  LiveSignal signal;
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

} // namespace pp::live
