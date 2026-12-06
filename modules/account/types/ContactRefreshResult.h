#pragma once

#include "core/people/ContactTypes.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>
#include "account/types/Names.h"

namespace pp::account {

/** What a contact refresh came to: which sources answered and what changed (the page says it in words). */
struct ContactRefreshResult {
  enum class Devices {
    NotAsked,   // no Account ID or no device to ask
    Answered,   // a device gave its account's card, and it checked out
    NotReached, // no device answered (offline, or what it gave did not hold)
  };
  /** One relay asked by Account ID, in the order asked (multi-relay R3). */
  struct RelayAsk {
    enum class Whose {
      Theirs, // one of the contact's relays (its card's list, else its QR locator's origin)
      Ours,   // one of our relays (or our other directories)
    };
    enum class Outcome {
      Answered,    // it keeps the account, and its answer verified: it was used
      NotFound,    // it answered, and does not know the account (not registered there)
      Unreachable, // it could not be asked (offline, a 5xx, a bad answer)
      Rejected,    // it answered, but not verifiably for this account: nothing of it was used, the next was asked
    };
    std::string origin;
    Whose whose = Whose::Theirs;
    Outcome outcome = Outcome::Unreachable;

    bool operator==(const RelayAsk&) const = default;
  };
  Devices devices = Devices::NotAsked;
  /** The relays asked, in order: the contact's in list order, then ours, up to the first whose answer verified. */
  std::vector<RelayAsk> relays;
  bool name_changed = false;
  bool photo_changed = false;
  bool keys_changed = false;
  bool devices_changed = false;
  /** Something else stored changed (a route, an address). */
  bool other_changed = false;
  /**
   * A relay's answer did not verify: it was for another account, or its keys (or its card) do not verify against the
   * contact's Account ID, or it carried neither. Nothing of it was used (Outcome::Rejected).
   */
  bool relay_keys_rejected = false;
  /**
   * A relay's answer named keys of an algorithm (or a KEM binding version) this build does not read (the row's
   * `keys_update_needed`): the contact needs a newer app here, not a forgery. Nothing of it was used (Rejected).
   */
  bool relay_keys_update_needed = false;
  /** The contact as stored after the refresh; empty when it is gone. */
  std::optional<Contact> contact;

  bool Changed() const { return name_changed || photo_changed || keys_changed || devices_changed || other_changed; }
  /** The relay whose answer was used; nullptr when none knew the account. */
  const RelayAsk* AnsweredBy() const;
  /** Neither the devices nor any relay answered. */
  bool NothingAnswered() const { return devices != Devices::Answered && AnsweredBy() == nullptr; }
};

} // namespace pp::account
