#pragma once

#include "delivery/ControlSend.h"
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
 * Invites to node relays, both ways, as one state Fact (relay_invite, RelayInviteFact.h):
 *
 * - **Ours to give:** the owner invites a contact to a relay we own: an invite signed with our account key (the
 *   provider's authority), 90 days, sent with the relay's link into the 1:1 chat with them (a line in both chats). The
 *   sweep renews one with less than 30 days left (RelayInviteDueForRenewal) and revokes those whose invitee is no
 *   longer invitable (removed or blocked). A revoke tells our relay (its signed `invite-revoke`: no new mail for the
 *   invitee; `delete_mail` deletes what waits), then the invitee. The invitee's answer is kept beside the invite.
 * - **Others' to us:** an invite from the relay's owner — signed by the sender's account key, naming us — is kept
 *   (the newest per relay); the person joins (the relay added) or declines it. A Join asks the relay first: an invite
 *   it no longer takes (ended, revoked) is refused, and the line says so. An end from the owner drops the invite, and
 *   the relay when we added it.
 *
 * Every later state (a renewal, a revoke, an answer) rides the lane to the other account and to our own other devices
 * (the kind's audience: both), so the owner's other devices see the end and the answer, and the invitee's stop offering
 * Join. It has arrived once both are handed over (HandOverMark, kept beside the field); at a start, Resume sends each
 * one whose mark is behind once more.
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
    /** Sends a later state to `account` on the control lane; `on_handed` when it ends (LaneHanded). */
    std::function<Roe<void>(const std::string& account, const ThreadMessage& message, LaneHanded on_handed)> send;
    /** Sends a later state to our own other devices on the control lane; `on_handed` as `send`'s. */
    std::function<Roe<void>(const ThreadMessage& message, LaneHanded on_handed)> notify_own;
    /** The invite's rows in the 1:1 chat with `account` take `fact` in (relay_invite::Merge). */
    std::function<void(const std::string& account, const relay_invite::Fact& fact)> mark;
    /** Tells our relay `relay` the invite of `invitee` ended (its signed `invite-revoke`). */
    std::function<Roe<void>(const OurNodeRelay& relay, const std::string& invitee, bool delete_mail)> revoke_at_relay;
    /**
     * Whether another account's relay `relay_id` still takes the invite we hold (its pay status, the invite with it:
     * `invite_required` when it does not). An error: not known (not reached); the Join goes on.
     */
    std::function<Roe<bool>(const RelayId& relay_id)> still_admitted;
    /** Adds the relay `relay_id` from the invite we hold (NodeRelaysWorkflow::AcceptInvite). */
    std::function<Roe<void>(const RelayId& relay_id)> join;
    /** `account` may hold our invites (a contact, not blocked). */
    std::function<bool(const std::string& account)> invitable;
    /** We added the relay `relay_id` from an invite that ended: it goes (the services follow). */
    std::function<void(const RelayId& relay_id)> drop_relay;
    /** The page reads the list again. */
    std::function<void()> changed;
    /** Unix ms; none: the wall clock. */
    std::function<int64_t()> now_ms;
  };

  RelayInvites(OurNodeRelaysStore& store, Ports ports);

  /** Invites `invitee` to our relay `relay_id` (one we own): a new opening line, the current invite's state raised. */
  Roe<void> Invite(const std::string& invitee, const RelayId& relay_id);
  /** Ends every invite of ours to `invitee`: our relays are told, then the invitee. */
  Roe<void> Revoke(const std::string& invitee, bool delete_mail);
  /** Renews, revokes: on messaging ready, on a contacts change, every six hours (the grants' sweep). */
  void Sweep();
  /**
   * Once at a start (messaging ready): each later state of ours whose mark is behind its field (not handed over before
   * the app stopped) is sent once more, its kept state.
   */
  void Resume();
  /**
   * A relay_invite from `sender` (its verified account). `message` is it as it will be stored: the opening of an invite
   * to us is marked ours to answer there (Join / Not now).
   */
  Roe<void> OnFact(const relay_invite::Fact& fact, const std::string& sender, ThreadMessage& message);
  /**
   * Joins the relay of the invite we hold to `relay_id`: refused (kInviteEnded) when the invite ran out or the relay
   * no longer takes it (stale-safe: an end we were not told of), and its line then says ended; else the relay is added
   * and the owner told.
   */
  Roe<void> Join(const RelayId& relay_id);
  /** Declines our invite to `relay_id` (kept, answered; the owner told). One to a relay we added stays: remove it. */
  Roe<void> Decline(const RelayId& relay_id);
  /** Invites we hold to relays we have not added, live and not answered (here or on another device of ours). */
  std::vector<ReceivedInvite> Pending() const;
  /** Who holds an invite of ours to `relay_id`. */
  std::vector<IssuedInvite> IssuedTo(const RelayId& relay_id) const;

  /** A Join of an invite that ended (ran out, ended or revoked by its owner): the Error's message. */
  static constexpr char kInviteEnded[] = "relay_invite_ended";
  /** No invite to answer (NodeRelaysWorkflow::kNoInvite). */
  static constexpr char kNoInvite[] = "relay_invite_none";

private:
  int64_t Now() const;
  std::string Ours() const;
  /** Which field of ours a lane send hands over: the owner's (to `invitee`) or our answer. */
  struct HandOff {
    RelayId relay_id;
    std::string invitee;
    bool owner = true;
    int64_t version = 0;
  };
  /** A later state of ours to send: where to, and what it hands over. */
  struct LaterState {
    std::string to;
    ThreadMessage message;
    HandOff handoff;
  };
  /** A fresh invite of ours: signed, `kMaxRelayInviteLifetimeMs` long. */
  Roe<RelayInvite> Issue(const RelayId& relay_id, const std::string& invitee) const;
  /** Our invite with these times, signed (a renewal sent again carries the same invite). */
  Roe<RelayInvite> Sign(const RelayId& relay_id, const std::string& invitee, int64_t issued_at,
                        int64_t expires_at) const;
  /** Sends `state` on the lane, outside `mu_`; its mark moves when it is handed over (Handed). */
  Roe<void> SendLater(const LaterState& state);
  /** `handoff` was handed over: its mark moves up; a revoke handed over is no longer kept. */
  void Handed(const HandOff& handoff);
  Roe<RelayInvite> CheckInvite(const relay_invite::Fact& fact, const std::string& sender) const;
  Roe<void> OnOwnersField(const relay_invite::Fact& fact, const std::string& sender, ThreadMessage& message);
  Roe<void> OnAnswer(const relay_invite::Fact& fact, const std::string& sender);
  /** The owner's field of an invite of ours, from another device of ours: kept (it hands it over), our line marked. */
  Roe<void> OnOwnOwnersField(const relay_invite::Fact& fact);
  /** Our answer, from another device of ours: kept (it hands it over), our line marked. */
  Roe<void> OnOwnAnswer(const relay_invite::Fact& fact);
  /** Our answer to the invite to `relay_id`: kept, its line marked, the owner told. */
  Roe<void> Answer(const RelayId& relay_id, const char* state);
  /** The invite to `relay_id` ended without our being told: dropped, and its line reads ended. */
  void Ended(const RelayId& relay_id);
  void Changed() const;

  OurNodeRelaysStore& store_;
  Ports ports_;
  std::mutex mu_;
};

} // namespace pp::delivery
