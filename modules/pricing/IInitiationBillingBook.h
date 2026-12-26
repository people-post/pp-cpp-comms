#pragma once

#include "pricing/types/PricingTypes.h"
#include "common/Error.h"

#include <cstdint>
#include <optional>
#include <string>
#include "pricing/types/Names.h"

namespace pp::pricing {

struct InitiationPeerBilling {
  InitiationBillingState state = InitiationBillingState::Closed;
  /**
   * The peer's floor: as Get gives it, the one PeerInitiationFloor picks; as kept, the one heard without a card (the
   * directory's entry, the peer's `charge_required`, an offer); 0 if unknown/missing.
   */
  int64_t floor_minor = 0;
  /** Outstanding or last offer from local initiator. */
  int64_t offer_minor = 0;
  /** Currency id (stub pp_credit). */
  std::string currency = kPaymentCurrencyId;
  /** The floor a relay refused our send with (`payment_required`) while no card of the peer was kept; none: none did. */
  std::optional<int64_t> relay_floor_minor;
};

/** What the peer's newest kept account card says: its floor, and when the card was issued. */
struct InitiationCardFloor {
  int64_t floor_minor = 0;
  int64_t issued_at = 0;
};

/**
 * The peer's floor: what its newest kept card says, which the peer signed. A relay's `payment_required` is the relay's own
 * word, and counts only while no card is known; then the floor heard otherwise (the directory's entry,
 * `charge_required`).
 */
int64_t PeerInitiationFloor(const InitiationPeerBilling& row, const std::optional<InitiationCardFloor>& card);

/**
 * Per-peer initiation billing as a feature that places or answers paid invites reads and moves it: a peer's row,
 * whether the pair is open, an offer made, the pair opened.
 */
class IInitiationBillingBook {
public:
  virtual ~IInitiationBillingBook() = default;

  virtual InitiationPeerBilling Get(const std::string& peer_identity) const = 0;
  virtual bool IsOpen(const std::string& peer_identity) const = 0;
  virtual Roe<void> MarkOffered(const std::string& peer_identity, int64_t offer_minor, int64_t floor_minor) = 0;
  virtual Roe<void> MarkOpen(const std::string& peer_identity) = 0;
};

} // namespace pp::pricing
