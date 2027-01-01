#pragma once

#include "core/crypto/RelayId.h"
#include "core/net/OurRelaysStore.h"
#include "core/net/RelayLink.h"
#include "core/net/certificate/NodeRelayRecords.h"
#include "core/people/internal/AmpRelays.h"

#include "common/Error.h"

#include <cstddef>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>
#include "delivery/types/Names.h"

namespace pp::delivery {

/**
 * Our node relays: relays with no `https://` address, a serving node reached over Amp at its PeerId, that we receive
 * on. A list of their own beside My relays' (OurRelaysStore, keyed by origin): a node relay is never the preferred
 * relay — it serves no blobs, push, directory or LLM — and the card names it in `amp_relays`, not `relays`.
 */
inline constexpr size_t kMaxOurNodeRelays = 4; // the card's amp_relays bound (pp-specs CARD_ENTRIES.md)

/**
 * An invite we issued to our relay (we own it): to whom, for how long, where the relay is, and whether its invitee
 * joined (our relay says so: `account_card`). Each device of ours derives it from the opening it holds — its own, or
 * the sent copy another device of ours filed — never synced. Ended invites are not kept.
 */
struct IssuedInvite {
  RelayId relay_id;
  std::string invitee_account_id;
  int64_t issued_at = 0;
  int64_t expires_at = 0;
  /** Where the relay is, as the opening's link: a device that does not list the relay reaches it there. */
  NodeRelayLink link;
  /** The invitee registered at our relay (read there). The relay holds the membership from then on. */
  bool joined = false;

  bool operator==(const IssuedInvite&) const = default;
};

/**
 * An invite another account gave us to its relay: pending until we add the relay, then its admission (the relay holds
 * the membership; NodeRelayPayments shows it the invite).
 */
struct ReceivedInvite {
  RelayInvite invite;
  NodeRelayLink link;
  /** "Not now" on this device: hidden here, nobody told. */
  bool not_now = false;
  /**
   * Until when it may be taken up here (Unix ms, our clock): its own end, held when it came to the longest an invite
   * lives. 0: kept before this was noted; its own end holds.
   */
  int64_t ends_at = 0;

  bool LiveAt(const int64_t now_ms) const { return (ends_at > 0 ? ends_at : invite.expires_at) > now_ms; }

  bool operator==(const ReceivedInvite&) const = default;
};

struct OurNodeRelay {
  RelayId relay_id;
  /** The PeerId Amp dials: its certificate's transport key's. */
  std::string peer_id;
  /** Where to dial it (RelayDialHints): from its link. */
  std::vector<std::string> addrs;
  /**
   * The relays its link names (PeerIds of the nodes holding its reservations, best first; mesh-types NamedRelays): a
   * node nothing can dial directly is reached through them. Empty for a node added before v0.36.0 or naming none.
   */
  std::vector<std::string> relays;
  /** The account its certificate names as owner (`owner` entry); "" when none. */
  std::string owner;
  /**
   * The person said this relay is theirs (OwnerWord), for one whose `owner` is our account. False: not said yet, a relay
   * kept before this was asked. Kept on this device alone.
   */
  bool owner_confirmed = false;
  /**
   * Another account's relay: which of its owner's invites we are in by, as the `issued_at` of the newest one a
   * registration it took went with (NoteJoinedBy); 0: it took none since we added it. A relay kept before this was
   * noted: the invite held when the list is read (Load); none when none is. Kept on this device alone (RevokedThrough).
   */
  std::optional<int64_t> joined_by;
  /** Its certificate (standard base64) as accepted when the relay was added; it is not read again later. */
  std::string certificate_b64;
  RelayRegistrationRecord registration;

  bool operator==(const OurNodeRelay&) const = default;
};

/**
 * The key a node relay goes by where relays are keyed by an origin-like string (inboxes and their cursors,
 * registrations, poll results): `node-relay:` and its relay id in lower-case hex, which RelayOriginKey leaves as it is
 * and no `https://` origin can equal.
 */
std::string NodeRelayKey(const RelayId& relay_id);
bool IsNodeRelayKey(const std::string& key);
/**
 * A relay key or origin as a log line carries it (pp-specs cpp-source-layout CS029): a node relay is a person's node, so
 * its key goes through LogId (`node-relay:` and 8 characters); any other key (an https relay's origin, a service's
 * endpoint) is written whole.
 */
std::string RelayKeyForLog(const std::string& key);

struct OurNodeRelaysList {
  std::vector<OurNodeRelay> relays;
  /**
   * How contacts deliver to us (the card's `delivery`): `first` (the default) or `all`, the person's choice. Kept here,
   * with the relays it is about; it covers the https relays too.
   */
  DeliveryMode delivery = DeliveryMode::First;
  /** Invites to other accounts' relays, one per relay, the newest kept: pending, or the admission of one added. */
  std::vector<ReceivedInvite> received;
  /** Invites we issued to our relays, one per relay and invitee, the newest kept (listed here or not). */
  std::vector<IssuedInvite> issued;

  const OurNodeRelay* Find(const RelayId& relay_id) const;
  /** By NodeRelayKey; null for any other key. */
  const OurNodeRelay* FindKey(const std::string& key) const;
  /** The card's `amp_relays`: each relay with its hints, in the list's order. */
  std::vector<AmpRelay> CardEntries() const;
  /** The card's `owned_relays`: those whose certificate names `account_id` as owner. */
  std::vector<RelayId> OwnedBy(const std::string& account_id) const;
  /** The invite we hold to `relay_id` (another account's relay); null when none. */
  const ReceivedInvite* InviteTo(const RelayId& relay_id) const;
  /**
   * What `relay_id`'s word that its owner revoked us (`"membership": "revoked"`) reaches here. It speaks of the
   * registration that relay holds of us, not of an invite we have not registered with: none when we list no such relay,
   * or it took no registration of ours since we added it (an earlier one may be held there still). Else the newest
   * invite, by its `issued_at`, that the word ends; a newer one stays. None noted: every
   * invite to it.
   */
  std::optional<int64_t> RevokedThrough(const RelayId& relay_id) const;
  bool operator==(const OurNodeRelaysList&) const = default;
};

/** A node relay's link that names no relay id or no PeerId (the Error's message: a code). */
inline constexpr const char* kRelayLinkUnreadable = "relay_link_unreadable";
/** `our_node_relays.json` is a newer app's (a newer schema): it is not changed (the Error's message: a code). */
inline constexpr const char* kNodeRelaysNewerApp = "relay_list_newer_app";

/**
 * `list` with `relay` added last. Refused (the code is the Error's message, RelayListProblemCode): one listed already
 * (`relay_already_listed`), a fifth (`relay_list_full`); no relay id or PeerId (kRelayLinkUnreadable).
 */
Roe<OurNodeRelaysList> WithNodeRelayAdded(const OurNodeRelaysList& list, OurNodeRelay relay);
/** `list` without `relay_id` (`relay_not_listed` when it is not there). */
Roe<OurNodeRelaysList> WithNodeRelayRemoved(const OurNodeRelaysList& list, const RelayId& relay_id);

/**
 * The profile's node relays and our delivery (`our_node_relays.json`, schema 1). None kept: an empty list. A newer
 * app's file (a newer schema) is refused and never written. Thread-safe (a registration answers on a worker).
 */
class OurNodeRelaysStore {
public:
  explicit OurNodeRelaysStore(std::string profile_data_dir);

  OurNodeRelaysList Load();
  OurNodeRelaysList List() const;
  /**
   * How the list is changed: `change` gets it as it is now, under the store's lock, and changes its own part; what
   * others changed before stays. It answers true to keep the change, false when there is nothing to change (nothing is
   * written). Its error, a newer app's file (kNodeRelaysNewerApp) or a file that could not be written leaves the list as
   * it was. `change` is quick and calls no one: not this store, no port. Answers what `change` answered.
   */
  Roe<bool> Update(const std::function<Roe<bool>(OurNodeRelaysList& list)>& change);
  /**
   * Sets the whole list, whatever it is now: a test's start. A list read earlier and put back would undo what landed
   * since; product code uses Update.
   */
  Roe<void> Replace(const OurNodeRelaysList& list);
  /** Keeps what the relay of `key` (NodeRelayKey) answered our registration with; nothing when it is not ours. */
  void Record(const std::string& key, const RelayRegistrationRecord& record);
  /** The relay `relay_id` took our registration, which went with the invite issued at `issued_at` (`joined_by`). */
  void NoteJoinedBy(const RelayId& relay_id, int64_t issued_at);

private:
  Roe<void> SaveLocked() const;

  std::string profile_data_dir_;
  mutable std::mutex mutex_;
  OurNodeRelaysList list_;
  bool newer_file_ = false;
};

/** The file's text for `list` (and back): tests and the store. */
std::string OurNodeRelaysToJson(const OurNodeRelaysList& list);
std::optional<OurNodeRelaysList> OurNodeRelaysFromJson(const std::string& text);

} // namespace pp::delivery
