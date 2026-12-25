#pragma once

#include "common/Error.h"
#include "crypto/Secret.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include "live/types/Names.h"

namespace pp::live {

/**
 * What a live session's seat at a media relay is named and proved by (pp-specs contracts/media/MEDIA_FRAMES.md § Seats
 * and keys, control v2): the client's side of it, which the mesh asks for and never makes. HKDF is HKDF-SHA256;
 * lp(x) is x's length as a u16 big-endian, then x; `peer` is the relay's PeerId in text, as its link authenticated it.
 *
 *   epoch_secret = HKDF(salt "pp-live relay seat secret v1", ikm media_key,    info label)            → 32 bytes
 *   name         = HKDF(salt "pp-mesh media-relay name v2",  ikm session_id,   info lp(peer))         → 16 bytes
 *   seat_key     = HKDF(salt "pp-mesh media-relay key v2",   ikm epoch_secret, info lp(peer) || name) → 32 bytes
 *
 * Frozen by vectors/media_relay_seat_vectors.json: every app and relay makes the same bytes.
 */
inline constexpr size_t kRelaySeatNameBytes = 16;
inline constexpr size_t kRelaySeatSecretBytes = 32;

/** A session's name at one relay. */
using RelaySeatName = std::array<uint8_t, kRelaySeatNameBytes>;
/** What an epoch's seat keys come from: never the media key itself, and never sent. */
using RelayEpochSecret = crypto::SecretArray<kRelaySeatSecretBytes>;
/** A seat's key at one relay, sent to that relay only. */
using RelaySeatKey = crypto::SecretArray<kRelaySeatSecretBytes>;

/**
 * The epoch secret of `media_key` (32 bytes, the epoch's key) for the product whose `label` this is (calls
 * "call_relay_seat", shows "broadcast_relay_seat"). Refused for a key of another size or an empty label.
 */
Roe<RelayEpochSecret> RelayEpochSecretOf(std::span<const uint8_t> media_key, std::string_view label);

/**
 * The name of the session `session_id` (as the product gives it to the mesh) at the relay `peer`. Refused for an empty
 * session id, or a PeerId that is empty or over 65535 bytes.
 */
Roe<RelaySeatName> RelaySeatNameAt(std::string_view session_id, std::string_view peer);

/** The seat's key at the relay `peer`, where the session is named `name`. Refused for such a PeerId or an unset secret. */
Roe<RelaySeatKey> RelaySeatKeyAt(const RelayEpochSecret& epoch_secret, std::string_view peer,
                                 const RelaySeatName& name);

} // namespace pp::live
