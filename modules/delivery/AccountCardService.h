#pragma once

#include "delivery/IAccountCardExchange.h"
#include "delivery/types/Audience.h"
#include "core/net/AccountKeyResolver.h"
#include "core/people/OwnCards.h"
#include "core/people/ContactsStore.h"
#include "core/people/IdentityStore.h"

#include "common/Error.h"
#include "common/Module.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include "delivery/types/Names.h"

namespace pp::delivery {

/**
 * Account cards between devices: serves this account's card to the devices that ask (AnswerCardRequest decides who may
 * have it), asks a device for its account's card, and learns an account's devices from the cards they give — the card
 * being the one thing that says a device speaks for an account. Any thread.
 */
class AccountCardService : public Module {
public:
  AccountCardService(IdentityStore& identity, OwnCards& own, AccountKeyResolver& keys, ContactsStore& contacts);

  /** Who may learn our address now: Everyone gives an unauthenticated asker our key card. None: Contacts. */
  void SetAudience(std::function<Audience()> audience) { audience_ = std::move(audience); }
  /**
   * Make a device reachable when no link to it is up (a circuit through the seed it is parked on, then a
   * punch when it may learn our address): `done(true)` once a link is up. Without it, only devices already linked are
   * asked.
   */
  void SetReach(std::function<void(const std::string& peer_id, std::function<void(bool reached)> done)> reach) {
    reach_ = std::move(reach);
  }
  /**
   * Serve and ask over `exchange`; null while the network is down. Kept weakly: each fetch holds it to its end, and
   * one the network stopped meanwhile answers "detached".
   */
  void Attach(const std::shared_ptr<IAccountCardExchange>& exchange);

  /** Ask device `peer_id` for `account_id`'s card; kept when it proves itself and lists that device. */
  void Fetch(const std::string& peer_id, const std::string& account_id,
             std::function<void(Roe<PeerCardRecord>)> on_done = {});
  /**
   * A message from `account_id`, verified, came over a link with `peer_id`: when its card does not list
   * that device yet, ask the device for it (once in a while per device).
   */
  void NoteDevice(const std::string& account_id, const std::string& peer_id);
  /** The PeerIds of `account_id`'s devices this device knows (kept cards). */
  std::vector<std::string> DevicesOf(const std::string& account_id);
  /** What is kept for `account_id` (no lookup). */
  Roe<std::optional<PeerCardRecord>> Kept(const std::string& account_id) { return keys_.Kept(account_id); }

  /** How long a device that answered is not asked again. */
  static constexpr int64_t kAskAgainAfterMs = 10 * 60 * 1000;
  /** A device not reached yet (its link is still coming up) is tried again this often, this many times. */
  static constexpr int64_t kRetryAfterMs = 15 * 1000;
  static constexpr int kMaxTries = 3;
  /**
   * How long making a device reachable may take before the ask counts it not reached (a reach that never answered held
   * the directory fallback behind it forever).
   */
  static constexpr int64_t kReachTimeoutMs = 20 * 1000;

private:
  /** How a fetch ended: answered (a card, or a refusal / a card that did not hold), or not reached. */
  enum class Outcome { Answered, NotReached };
  /** Ask over each of `link_keys` in turn until one is reached; the card must list `peer_id`. */
  void FetchOver(std::vector<std::string> link_keys, const std::string& peer_id, const std::string& account_id,
                 std::function<void(Outcome, Roe<PeerCardRecord>)> on_done);
  AccountCardReply Answer(const AccountCardRequest& request, const std::string& remote_peer_id);
  /** A contact's device rows follow its account's card (so dials to them pass the address audience). */
  void AddDevicesToContact(const PeerCardRecord& record);

  IdentityStore& identity_;
  OwnCards& own_;
  AccountKeyResolver& keys_;
  ContactsStore& contacts_;
  std::function<Audience()> audience_;
  std::function<void(const std::string&, std::function<void(bool)>)> reach_;
  /** FetchOver, and when nothing was reached, once more after making `peer_id` reachable. */
  void FetchReaching(const std::string& peer_id, const std::string& account_id,
                     std::function<void(Outcome, Roe<PeerCardRecord>)> on_done);
  std::mutex mutex_;
  std::weak_ptr<IAccountCardExchange> exchange_;
  struct Asking {
    int64_t next_allowed_ms = 0; // util::MonotonicNowMs
    int tries = 0;
  };
  std::unordered_map<std::string, Asking> asking_;
  /** Outlives this service in the retry timers' captures. */
  std::shared_ptr<int> alive_ = std::make_shared<int>(0);
};

} // namespace pp::delivery
