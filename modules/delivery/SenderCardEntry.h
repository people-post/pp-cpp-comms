#pragma once

#include "common/Error.h"
#include "common/ExtArea.h"

#include <cstdint>
#include <optional>
#include "delivery/types/Names.h"
#include "delivery/types/RelayEnvelope.h"

namespace pp::delivery {

/**
 * The envelope's signed entry `sender_card` (pp-specs contracts/EXTENSION_TYPES.md; not critical): the `issued_at` of
 * the newest account card of its own that the sending device holds as it signs, as that card states it. Its value is a
 * u64 BE from 1 to 2^63 - 1, the numbers an account card's `issued_at` can be; an entry of another length or outside that
 * says nothing, and the envelope is as good.
 *
 * It says which card the device's signature is under (InboundSender). `sender_card_at` says the same beside the
 * signature, for a receiver that does not read the entry; it counts only where no entry says a card.
 */
inline constexpr uint16_t kExtSenderCard = 0x000a;

/** `ext` with the entry for a card issued at `issued_at`, the others as they were; as it came when the time is no card's. */
Roe<pp::ExtArea> WithSenderCard(const pp::ExtArea& ext, int64_t issued_at);

/** The card the entry names, when `ext` has one that says something. Worth what the signature over `ext` is. */
std::optional<int64_t> SenderCardOf(const pp::ExtArea& ext);

/** The card `envelope` says it was signed under: its entry's word, else the field's beside the signature. */
std::optional<int64_t> CardNamedBy(const RelayEnvelope& envelope);

} // namespace pp::delivery
