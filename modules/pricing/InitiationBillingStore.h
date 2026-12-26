#pragma once

#include "pricing/IInitiationBillingBook.h"
#include "pricing/types/PricingTypes.h"
#include "common/Error.h"
#include "common/Module.h"

#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include "pricing/types/Names.h"

namespace pp::pricing {

/**
 * Per-peer initiation billing state. Persists under profile `initiation_billing.json`. Keyed by the peer's Account ID
 * (or a peer id where no account is known). Schema 2, also its floor: an older, unversioned or newer file is refused
 * (release 1 starts clean).
 *
 * A peer's floor is read from its newest kept account card when one is known (CardFloors), and only without one from a
 * relay's `payment_required`, then the directory's or `charge_required` (PeerInitiationFloor): Get gives that one.
 */
class InitiationBillingStore : public Module, public IInitiationBillingBook {
public:
  static constexpr uint64_t kSchemaVersion = 2;
  static constexpr uint64_t kFloorSchemaVersion = 2;

  explicit InitiationBillingStore(std::string data_dir);

  /**
   * Reads the file. One it cannot read (newer, below the floor, not JSON) is kept as it is: this run's rows live in
   * memory and every save is refused, until a Load that reads.
   */
  Roe<void> Load();
  Roe<void> Save() const;

  /** What the peer's newest kept card says; none: no card known (or no account). */
  using CardFloors = std::function<std::optional<InitiationCardFloor>(const std::string& peer_identity)>;
  /** Where the peers' cards are read (the owner's kept cards); none: no card is ever known. */
  void SetCardFloors(CardFloors card_floors);

  InitiationPeerBilling Get(const std::string& peer_identity) const override;
  Roe<void> Set(const std::string& peer_identity, InitiationPeerBilling row);

  /** Directory / lookup refresh, `charge_required` — does not open the relationship. Used while no card is known. */
  Roe<void> SetFloor(const std::string& peer_identity, int64_t floor_minor);
  /**
   * A relay refused our send to the peer with `floor_minor` (`payment_required`), and the peer's card has been fetched
   * again since. The pair closes when the peer charges: by its card, whatever the relay said, or, with no card known, by the
   * relay's word, kept until one is. A card that asks for nothing leaves the pair as it is.
   */
  Roe<void> RelayAsksPayment(const std::string& peer_identity, int64_t floor_minor);

  Roe<void> MarkOffered(const std::string& peer_identity, int64_t offer_minor, int64_t floor_minor) override;
  Roe<void> MarkOpen(const std::string& peer_identity) override;
  Roe<void> MarkClosed(const std::string& peer_identity);

  bool IsOpen(const std::string& peer_identity) const override;

private:
  std::string Path() const;
  Roe<void> LoadUnlocked();
  Roe<void> SaveUnlocked() const;

  std::optional<InitiationCardFloor> CardFloorOf(const std::string& peer_identity) const;

  std::string data_dir_;
  CardFloors card_floors_;
  mutable std::mutex mutex_;
  std::unordered_map<std::string, InitiationPeerBilling> rows_;
  /** Why the last Load did not read the file; set: no save writes it. */
  std::optional<std::string> refused_;
};

} // namespace pp::pricing
