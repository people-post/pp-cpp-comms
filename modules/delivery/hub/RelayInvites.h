#pragma once

#include "delivery/OurNodeRelays.h"
#include "delivery/RelayInviteFact.h"

#include "core/net/certificate/NodeRelayRecords.h"
#include "core/net/certificate/RelayOwnership.h"

#include "common/Error.h"

#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>
#include "delivery/types/Names.h"

namespace pp::delivery {

/**
 * Invites to node relays, both ways (node_invite, RelayInviteFact.h). Between the apps only the opening travels: the
 * relay holds membership (pp-specs NODE_RELAY_RECORDS.md § Membership).
 *
 * - **Ours to give:** the owner invites a contact to a relay we own: an invite signed with our account key (the
 *   provider's authority), 90 days, sent with the relay's link into the 1:1 chat with them (a line in both chats). Our
 *   line reads waiting, then joined once our relay knows the invitee (`account_card`: registered), or ended when we
 *   revoke it or it ran out unjoined (Check). A revoke tells our relay (its signed `invite-revoke`: no new mail for the
 *   invitee; `delete_mail` deletes what waits); the relay tells the invitee.
 * - **Others' to us:** an invite from the relay's owner — signed by the sender's account key, naming us — is kept
 *   (the newest per relay). A Join asks the relay first: an invite it no longer takes is refused, and the line says
 *   ended. "Not now" hides it on this device. When the relay says our membership was revoked, the relay goes at once
 *   and the line says ended (Revoked).
 *
 * Any thread; one change at a time.
 */
class RelayInvites {
public:
  struct Ports {
    /** Our Account ID ("": none yet). */
    std::function<std::string()> account_id;
    /** Signs with our account key: the provider's authority over the relays we own. */
    ProviderBytesSigner sign;
    /** `account`'s account signing key (typed, standard base64) as its kept card holds it; none: not known. */
    std::function<std::optional<std::string>(const std::string& account)> account_key;
    /** Sends the opening (a line) into the 1:1 chat with `account`: held and retried as any message. */
    std::function<Roe<void>(const std::string& account, const ThreadMessage& message)> open;
    /** The opening of `relay_id` to `invitee` in the 1:1 chat with `account` reads `state` (relay_invite::Mark). */
    std::function<void(const std::string& account, const RelayId& relay_id, const std::string& invitee,
                       relay_invite::LineState state)>
        mark;
    /** Tells our relay `relay` the invite of `invitee` ended (its signed `invite-revoke`). */
    std::function<Roe<void>(const OurNodeRelay& relay, const std::string& invitee, bool delete_mail)> revoke_at_relay;
    /** Whether our relay `relay` knows `invitee` (`account_card`: registered). An error: not known (not reached). */
    std::function<Roe<bool>(const OurNodeRelay& relay, const std::string& invitee)> joined;
    /**
     * Whether another account's relay `relay_id` still takes the invite we hold (its pay status, the invite with it:
     * `invite_required` when it does not). An error: not known (not reached); the Join goes on.
     */
    std::function<Roe<bool>(const RelayId& relay_id)> still_admitted;
    /** Adds the relay `relay_id` from the invite we hold (NodeRelaysWorkflow::AcceptInvite). */
    std::function<Roe<void>(const RelayId& relay_id)> join;
    /** `account` may hold our invites (a contact, not blocked). */
    std::function<bool(const std::string& account)> invitable;
    /** We added the relay `relay_id` and may no longer use it: it goes (the services follow). */
    std::function<void(const RelayId& relay_id)> drop_relay;
    /** The page reads the list again. */
    std::function<void()> changed;
    /** Unix ms; none: the wall clock. */
    std::function<int64_t()> now_ms;
  };

  RelayInvites(OurNodeRelaysStore& store, Ports ports);

  /** Invites `invitee` to our relay `relay_id` (one we own): a new opening line, the invite kept until it ends. */
  Roe<void> Invite(const std::string& invitee, const RelayId& relay_id);
  /** Ends every invite of ours to `invitee`: our relays are told, our lines read ended. */
  Roe<void> Revoke(const std::string& invitee, bool delete_mail);
  /**
   * Our invites, read at our relays: one whose invitee registered is joined; one that ran out unjoined ends; those of
   * an account no longer invitable (removed or blocked) are revoked. Blocking (the relay's calls): a worker.
   */
  void Check();
  /**
   * An opening from `sender` (its verified account). `message` is it as it will be stored: the opening of an invite to
   * us is marked ours to answer there (Join / Not now).
   */
  Roe<void> OnOpening(const relay_invite::Opening& opening, const std::string& sender, ThreadMessage& message);
  /**
   * Joins the relay of the invite we hold to `relay_id`: refused (kInviteEnded) when the invite ran out or the relay
   * no longer takes it (stale-safe), and its line then says ended; else the relay is added and the line says joined.
   */
  Roe<void> Join(const RelayId& relay_id);
  /** "Not now" on our invite to `relay_id`: hidden on this device, nobody told. One to a relay we added stays. */
  Roe<void> NotNow(const RelayId& relay_id);
  /**
   * Another account's relay `relay_id` says the owner revoked us (`"membership": "revoked"`): the relay goes at once,
   * as for a provider's `receipt_revoked`, and the invite's line says ended. Applied again to the same effect.
   */
  void Revoked(const RelayId& relay_id);
  /** Invites we hold to relays we have not added, not run out, and not put off here ("Not now"). */
  std::vector<ReceivedInvite> Pending() const;
  /** Who holds an invite of ours to `relay_id`, joined or waiting. */
  std::vector<IssuedInvite> IssuedTo(const RelayId& relay_id) const;

  /** A Join of an invite that ended (ran out, revoked, or no longer taken by the relay): the Error's message. */
  static constexpr char kInviteEnded[] = "relay_invite_ended";
  /** No invite to answer (NodeRelaysWorkflow::kNoInvite). */
  static constexpr char kNoInvite[] = "relay_invite_none";

private:
  int64_t Now() const;
  std::string Ours() const;
  /** A fresh invite of ours: signed, `kMaxRelayInviteLifetimeMs` long. */
  Roe<RelayInvite> Issue(const RelayId& relay_id, const std::string& invitee) const;
  Roe<RelayInvite> CheckInvite(const relay_invite::Opening& opening, const std::string& sender) const;
  /** Our invite of `invitee` to `relay_id`, issued at `issued_at`, read: joined (kept), or ended (dropped). */
  void Settle(const RelayId& relay_id, const std::string& invitee, int64_t issued_at, relay_invite::LineState state);
  /** The invite to `relay_id` ended without our being told: dropped, and its line reads ended. */
  void Ended(const RelayId& relay_id);
  void Mark(const std::string& account, const RelayId& relay_id, const std::string& invitee,
            relay_invite::LineState state) const;
  void Changed() const;

  OurNodeRelaysStore& store_;
  Ports ports_;
  std::mutex mu_;
};

} // namespace pp::delivery
