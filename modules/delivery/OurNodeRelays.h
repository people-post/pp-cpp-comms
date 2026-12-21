#pragma once

#include "delivery/types/FactField.h"

#include "core/crypto/RelayId.h"
#include "core/net/OurRelaysStore.h"
#include "core/net/RelayLink.h"
#include "core/net/certificate/NodeRelayRecords.h"
#include "core/people/internal/AmpRelays.h"

#include "common/Error.h"

#include <cstddef>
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
 * An invite we issued to our relay (we own it): to whom, for how long, our field of it (its state and version,
 * relay_invite) and its invitee's answer when one came.
 */
struct IssuedInvite {
  std::string invitee_account_id;
  int64_t issued_at = 0;
  int64_t expires_at = 0;
  /**
   * Ours: issued or renewed; revoked while that is not handed over yet (then it is no longer listed). Only live ones
   * are the invitee's (Live).
   */
  FactField owner{.state = "issued", .version = 1};
  /** How far `owner` arrived: the opening rides the stream (handed over once sent), the later states the lane. */
  HandOverMark owner_handed;
  /** The invitee's: accepted or declined. */
  std::optional<FactField> answer;

  /** Issued or renewed. */
  bool Live() const;

  bool operator==(const IssuedInvite&) const = default;
};

/**
 * An invite another account gave us to its relay: pending until we add the relay, then its admission. The owner's
 * field as we last heard it, and our answer.
 */
struct ReceivedInvite {
  RelayInvite invite;
  NodeRelayLink link;
  FactField owner{.state = "issued", .version = 1};
  /** Ours: accepted or declined. */
  std::optional<FactField> answer;
  /** How far `answer` arrived at the owner (the lane). */
  HandOverMark answer_handed;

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
  /** Its certificate as last accepted (standard base64): checked again on each connection, the sequence never lower. */
  std::string certificate_b64;
  RelayRegistrationRecord registration;
  /** Ours (we own it): the invites we issued to it, by invitee. */
  std::vector<IssuedInvite> invites;

  bool operator==(const OurNodeRelay&) const = default;
};

/**
 * The key a node relay goes by where relays are keyed by an origin-like string (inboxes and their cursors,
 * registrations, poll results): `node-relay:` and its relay id in lower-case hex, which RelayOriginKey leaves as it is
 * and no `https://` origin can equal.
 */
std::string NodeRelayKey(const RelayId& relay_id);
bool IsNodeRelayKey(const std::string& key);

struct OurNodeRelaysList {
  std::vector<OurNodeRelay> relays;
  /**
   * How contacts deliver to us (the card's `delivery`): `first` (the default) or `all`, the person's choice. Kept here,
   * with the relays it is about; it covers the https relays too.
   */
  DeliveryMode delivery = DeliveryMode::First;
  /** Invites to other accounts' relays, one per relay, the newest kept: pending, or the admission of one added. */
  std::vector<ReceivedInvite> received;

  const OurNodeRelay* Find(const RelayId& relay_id) const;
  /** By NodeRelayKey; null for any other key. */
  const OurNodeRelay* FindKey(const std::string& key) const;
  /** The card's `amp_relays`: each relay with its hints, in the list's order. */
  std::vector<AmpRelay> CardEntries() const;
  /** The card's `owned_relays`: those whose certificate names `account_id` as owner. */
  std::vector<RelayId> OwnedBy(const std::string& account_id) const;
  /** The invite we hold to `relay_id` (another account's relay); null when none. */
  const ReceivedInvite* InviteTo(const RelayId& relay_id) const;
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
   * Keeps `list` (at most four; the first four kept); a relay listed before keeps a newer registration record. Refused
   * for a newer app's file (kNodeRelaysNewerApp).
   */
  Roe<void> Replace(const OurNodeRelaysList& list);
  /** Keeps what the relay of `key` (NodeRelayKey) answered our registration with; nothing when it is not ours. */
  void Record(const std::string& key, const RelayRegistrationRecord& record);
  /** Keeps a newer certificate the relay proved (a new transport key: a higher sequence). */
  void KeepCertificate(const RelayId& relay_id, const std::string& certificate_b64);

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
