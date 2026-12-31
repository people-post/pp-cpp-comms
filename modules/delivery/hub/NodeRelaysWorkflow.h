#pragma once

#include "delivery/OurNodeRelays.h"

#include "core/net/RelayLink.h"
#include "core/net/certificate/RelayCertificate.h"

#include "common/Error.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>
#include "delivery/types/Names.h"

namespace pp::delivery {

/** What the person said of a node relay whose certificate names their account as owner. */
enum class OwnerWord : uint8_t {
  /** Nothing yet: not asked, as at the first try of a link. */
  NotGiven = 0,
  /** "It is mine." */
  Mine = 1,
};

/** A node relay as the page shows it (My relays, beside the https relays). */
struct NodeRelayStatus {
  std::string key; // NodeRelayKey: what NotePolled and the registrations name it by
  RelayId relay_id;
  std::string peer_id;
  /** Its certificate names this account as owner (the card's owned_relays). */
  bool ours = false;
  /**
   * `ours`, and the person said so (OwnerWord; ConfirmOwner). False for one of ours: it was kept before this was asked,
   * and a page asks. What trusts a relay for being the person's own reads this one, not `ours`.
   */
  bool owner_confirmed = false;
  /** The Account ID its certificate names as owner (a friend's relay: whose it is). */
  std::string owner;
  RelayRegistrationRecord registration;
  /** Polled since the app started (`reachable` says how the last poll went). */
  bool polled = false;
  /** Polled lately and it answered; false: not polled yet, or its last poll failed. */
  bool reachable = false;
};

/**
 * Our node relays: adding one by its link (pp-specs contracts/relay/LINK.md) and removing it. A node relay is checked
 * before it is kept — reached over Amp at the link's PeerId, its certificate proving the link's relay id, serving Amp
 * and certifying that PeerId (FetchAmpRelayIdentity) — and the services follow the list (the ports): its inbox polled
 * and watched, our registration there, the card's `amp_relays` / `owned_relays`.
 *
 * Only the main device changes the list, as My relays'. Our own relays, and another account's that invited us (we hold
 * its owner's invite: RelayInvites); one whose certificate names another owner, or none, is refused (kNotOurs).
 *
 * **Ours takes both:** its certificate names our account, and the person said it is theirs (OwnerWord). Add is where
 * that is held: without the word it refuses such a relay (kOwnerWordNeeded) and nothing is written, so an app that does
 * not ask cannot add its person's own node. A relay of a claim code (pp-specs contracts/relay/CLAIM.md) goes through Add
 * too; the claim makes the node name the account, so an app asks before it claims.
 *
 * Calls block (Amp, the file): a worker thread. One change at a time.
 */
class NodeRelaysWorkflow {
public:
  struct Ports {
    /** This device is the account's main device (the card's list is the master's). */
    std::function<bool()> main_device;
    /** Our Account ID. */
    std::function<std::string()> account_id;
    /** The relay `link` names, asked over Amp and checked (FetchAmpRelayIdentity, `pinned`: the link's relay id). */
    std::function<Roe<RelayCertificate>(const NodeRelayLink& link)> identity;
    /** The services follow the list now (the clients, inboxes, registrations and the card). */
    std::function<Roe<void>()> apply;
    /** Before a relay goes: our registration there is revoked (best effort; the relay may be off). */
    std::function<void(const OurNodeRelay& relay)> leave;
    /** The page reads the list again. */
    std::function<void()> changed;
  };

  NodeRelaysWorkflow(OurNodeRelaysStore& store, Ports ports);

  /**
   * Adds the relay whose link is in `text` (a chat line may wrap it). The error's message is a code: RelayListProblem's
   * (relay_list_full, relay_already_listed, relay_not_main_device), the store's (kNodeRelaysNewerApp), or one below.
   * A file the store could not write is an error, not a code. `word`: what the person said of this relay, needed when
   * its certificate names our account (kOwnerWordNeeded without it) and not used for another account's.
   *
   * A relay listed already is left as it is, whatever `word` says (relay_already_listed). The person's word for one of
   * ours goes through ConfirmOwner: an app that asked before a link or a claim code was read again calls it then.
   */
  Roe<void> Add(const std::string& text, OwnerWord word);
  /**
   * The person says that a listed relay of ours, kept before this was asked, is theirs. Said already: nothing changes.
   * Saying that it is not is Remove. kNotListed for a relay not listed, or listed but another account's.
   */
  Roe<void> ConfirmOwner(const RelayId& relay_id);
  /**
   * Adds the relay of an invite we hold (RelayInvites): as Add, by the link the invite came with. An invite is no word
   * of the person's: one to a relay whose certificate names our account is refused (kOwnerWordNeeded).
   */
  Roe<void> AcceptInvite(const RelayId& relay_id);
  Roe<void> Remove(const RelayId& relay_id);
  /**
   * The link text of our relay `relay_id` (EncodeRelayLink: its PeerId, relay id, address hints and the relays its link
   * named), as kept, for the person to share. kNotListed for a relay not listed, or listed but another account's.
   */
  Roe<std::string> LinkText(const RelayId& relay_id) const;
  /** How contacts deliver to us: kept, then on our card (the services follow, as for a change of relays). */
  Roe<void> SetDelivery(DeliveryMode mode);
  DeliveryMode Delivery() const;
  /** An inbox of a node relay was polled (`key`: NodeRelayKey). Any thread. */
  void NotePolled(const std::string& key, bool ok);
  std::vector<NodeRelayStatus> Status() const;
  /** The profile closes: changes from now on are refused (kClosed); waits for one in progress. */
  void Close();

  /** No `pp-relay-v1:` link in the text, or one that names no relay. */
  static constexpr const char* kLinkUnreadable = kRelayLinkUnreadable;
  /** Its PeerId did not answer over Amp (not reachable now, or not a relay). */
  static constexpr const char* kUnreachable = "relay_unreachable";
  /** It answered, but did not prove the relay its link names, or does not serve Amp at that PeerId. */
  static constexpr const char* kIdentityUnavailable = "relay_identity_unavailable";
  /** Its certificate is newer than this app reads. */
  static constexpr const char* kUpgrade = "relay_needs_app_upgrade";
  /** Its certificate names another owner (or none), and we hold no invite of that owner's to it. */
  static constexpr const char* kNotOurs = "relay_not_ours";
  /** Its certificate names our account, and the person has not said that it is theirs (Add's `word`). */
  static constexpr const char* kOwnerWordNeeded = "relay_owner_word_needed";
  /** AcceptInvite: no invite to that relay is held. */
  static constexpr const char* kNoInvite = "relay_invite_none";
  /** No such relay of ours (LinkText, ConfirmOwner): unknown, or another account's. */
  static constexpr const char* kNotListed = "relay_not_listed";
  /** The services did not follow the change (it was undone). */
  static constexpr const char* kNotApplied = "relay_list_not_applied";
  /** The profile closed (Close), or messaging is not up yet. */
  static constexpr const char* kClosed = "relay_list_closed";

private:
  /** A change of the list, made on the list as it is then (OurNodeRelaysStore::Update). */
  using Change = std::function<Roe<bool>(OurNodeRelaysList& list)>;
  /**
   * Makes `change`, then the services follow. When they do not, `undo` takes back what `change` did and nothing else: an
   * invite or a registration's answer that landed meanwhile stays.
   */
  Roe<void> Commit(const Change& change, const Change& undo);

  OurNodeRelaysStore& store_;
  Ports ports_;
  std::mutex change_mutex_;
  std::atomic<bool> closed_{false};
  mutable std::mutex reach_mutex_;
  std::vector<std::pair<std::string, bool>> reach_; // guarded by reach_mutex_: key, last poll ok
};

} // namespace pp::delivery
