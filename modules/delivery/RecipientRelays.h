#pragma once

#include "core/net/AccountKeyResolver.h"
#include "delivery/RelaySendCoordinator.h"
#include "common/Error.h"
#include "common/Module.h"

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>
#include "delivery/types/Names.h"

namespace pp::delivery {

/**
 * A recipient's relays, for sending in list order: the list of the newest card we keep for its account (KeptRelays;
 * before any card, the relays it started with: a QR locator's origin), and — when every relay on it said the recipient
 * is not registered there — its newest card fetched: from its devices over the mesh (the card exchange, bounded by
 * kDeviceAskTimeoutMs), then from the directories of our relays and our other directory providers, which keep the card
 * each account registered with. A card is kept only once it verifies against the Account ID (AccountKeyResolver).
 * Refresh blocks: a worker's (the send's).
 */
class RecipientRelays : public Module {
public:
  static constexpr int64_t kDeviceAskTimeoutMs = 8 * 1000;

  /** Asks `peer_id` for `account_id`'s card over the mesh (AccountCardService::Fetch); `done` once, any thread. */
  using DeviceAsk = std::function<void(const std::string& peer_id, const std::string& account_id,
                                       std::function<void(Roe<PeerCardRecord>)> done)>;
  /** The card a relay keeps for `account_id` (FetchStoredAccountCard); none when it keeps none. */
  using StoredCardFetch =
      std::function<Roe<std::optional<Object>>(const std::string& relay_origin, const std::string& account_id)>;

  RecipientRelays(AccountKeyResolver& keys, DeviceAsk ask_device);

  /**
   * Whose directories are asked for a stored card, in order: our relays, preferred first, then our other directory
   * providers (where we may have found the account).
   */
  void SetDirectories(std::vector<std::string> origins);
  /**
   * The relays an account starts with while no account card of it is kept (a contact added by QR: its locator's
   * preferred origin, ContactRelays); none set: none.
   */
  void SetStartingRelays(std::function<std::vector<std::string>(const std::string& account_id)> starting) {
    std::lock_guard lock(mutex_);
    starting_ = std::move(starting);
  }
  /** Tests: how a stored card is fetched (default: over HTTP). */
  void SetStoredCardFetch(StoredCardFetch fetch) { fetch_stored_ = std::move(fetch); }

  /**
   * The relays of `account_id`'s kept card, preferred first, each with the relay id the card names (before one, its
   * starting relays, none named); empty: none known.
   */
  std::vector<AccountCardRelay> Of(const std::string& account_id);
  /** Its relays reached over Amp: its newest card's `amp_relays`; none without a card. */
  std::vector<AmpRelay> AmpOf(const std::string& account_id);
  /** How it asks to be delivered to: its newest card's `delivery`; `first` without one. */
  DeliveryMode DeliveryOf(const std::string& account_id);
  /**
   * Every device of the account has each bit of `features` (core/people/DeviceFeatures.h): its newest card's
   * `device_features` entry says so (AccountHasFeatures). False without a card, or a card without the entry. Our own
   * account reads the same way: our card is kept among the others.
   */
  bool HasFeatures(const std::string& account_id, uint32_t features);
  /** Its newest card asks for no payment from a stranger; false without a card, or with a price on it. */
  bool FreeByCard(const std::string& account_id);
  /** Fetch `account_id`'s newest card and give its relays (blocking, bounded). */
  std::vector<AccountCardRelay> Refresh(const std::string& account_id);
  /**
   * The same, for a card that may have changed: not when it was fetched this way under kRefreshAgainAfterMs ago, and a
   * fetch that runs is waited for, kRefreshWaitMs at most. So relays that make us doubt a card cost one fetch a minute.
   */
  void RefreshIfDue(const std::string& account_id);
  static constexpr int64_t kRefreshAgainAfterMs = 60 * 1000;
  static constexpr int64_t kRefreshWaitMs = 12 * 1000;
  /** Test: the clock of RefreshIfDue (monotonic ms). */
  void SetClock(std::function<int64_t()> now_ms);
  /** For the relay sends (RelaySendCoordinator::SetRoutes); valid while this lives. */
  RelayRoutes Routes();

private:
  /** Asks the account's kept devices in turn until one gives a card that checks out; false when none did. */
  bool AskDevices(const std::string& account_id);
  void AskDirectories(const std::string& account_id);

  AccountKeyResolver& keys_;
  DeviceAsk ask_device_;
  StoredCardFetch fetch_stored_;
  std::mutex mutex_;
  std::vector<std::string> directories_;
  std::function<std::vector<std::string>(const std::string& account_id)> starting_;
  std::function<int64_t()> now_ms_;
  /** RefreshIfDue: the accounts being fetched, and when each was last (monotonic ms). */
  std::set<std::string> refreshing_;
  std::map<std::string, int64_t> refreshed_at_;
  std::condition_variable refreshed_;
};

} // namespace pp::delivery
