#pragma once

#include "delivery/NodeRelayMembers.h"
#include "delivery/OurNodeRelays.h"
#include "delivery/RelayInviteFact.h"

#include "core/net/certificate/NodeRelayRecords.h"
#include "core/net/certificate/RelayOwnership.h"

#include "common/Error.h"

#include <chrono>
#include <condition_variable>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include "delivery/types/Names.h"

namespace pp::delivery {

/**
 * Invites to node relays, both ways (node_invite, RelayInviteFact.h). Between the apps only the opening travels: the
 * relay holds membership (pp-specs NODE_RELAY_RECORDS.md § Membership).
 *
 * - **Ours to give:** the owner invites a contact to a relay we own: an invite signed with our account key (the
 *   provider's authority), 90 days, sent with the relay's link into the 1:1 chat with them (a line in both chats). Our
 *   line reads waiting, then joined once our relay lists the invitee as a member (`owner-members`), or ended when the
 *   relay lists it revoked (by any device of ours, or the operator) or it ran out unjoined (Check, Read, Apply). Each
 *   device of ours keeps the invite from the opening it holds: its own, or the sent copy another device of ours filed
 *   (OnOwnOpening); none is synced, and each reads the same list. A revoke tells our relay (its signed
 *   `invite-revoke`: no new mail for the invitee; `delete_mail` deletes what waits); the relay tells the invitee.
 * - **Others' to us:** an invite from the relay's owner — signed by the sender's account key, naming us — is kept
 *   (the newest per relay). A Join asks the relay first: an invite it no longer takes is refused, and the line says
 *   ended. "Not now" hides it on this device. When a relay we joined says our membership was revoked, the relay goes at
 *   once and the line says ended (Revoked); an invite given since stays, to be joined.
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
    /**
     * The openings of `relay_id` to `invitee` in the 1:1 chat with `account`, of the invites in `issued`, read `state`
     * (relay_invite::Mark).
     */
    std::function<void(const std::string& account, const RelayId& relay_id, const std::string& invitee,
                       const relay_invite::IssuedSpan& issued, relay_invite::LineState state)>
        mark;
    /**
     * Tells our relay the invite `issued` ended (its `invite-revoke`, signed at `at_ms`), reached as listed or at its
     * link.
     */
    std::function<Roe<void>(const IssuedInvite& issued, bool delete_mail, int64_t at_ms)> revoke_at_relay;
    /**
     * Who our relay `relay_id` holds (`owner-members`, every page), reached as listed or at `link` (an invite's). An
     * error: not known (not reached, a relay from before the call).
     */
    std::function<Roe<NodeRelayMembers>(const RelayId& relay_id, const NodeRelayLink& link)> members;
    /**
     * Whether another account's relay `relay_id` still takes the invite we hold (its pay status, the invite with it:
     * `invite_required` when it does not). That it revoked an earlier registration of ours is no answer to that: the
     * registration the Join makes is. An error: not known (not reached); the Join goes on.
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

  /** `revoke_wait`: how long an Invite waits for a Revoke before it (tests give a short one). */
  RelayInvites(OurNodeRelaysStore& store, Ports ports, std::chrono::milliseconds revoke_wait = kRevokeWait);

  /**
   * Invites `invitee` to our relay `relay_id` (one we own): a new opening line, the invite kept until it ends. It is kept
   * before the line goes out: one that cannot be kept is not sent, one not sent is not kept (an earlier one to them
   * is, as it was), and a relay removed meanwhile takes it along, though the line went out. While a Revoke of theirs is
   * on its way to that relay it waits for its answer, so that the relay takes the new invite, but no longer than
   * kRevokeWait: then it is refused (kRevokeUnderWay) and nothing is sent. Issued later than the last
   * revoke of theirs there this object signed and than the invite it replaces (StampAfter). Blocking: a worker.
   */
  Roe<void> Invite(const std::string& invitee, const RelayId& relay_id);
  /**
   * Ends every invite of ours to `invitee`: our relays are told, our lines read ended. One that another device of ours
   * sent while a relay was told is newer than what was revoked: it stays, to be revoked by itself. Blocking: a worker.
   */
  Roe<void> Revoke(const std::string& invitee, bool delete_mail);
  /**
   * Our invites, read at our relays (one `owner-members` per relay, Apply): those of an account no longer invitable
   * (removed or blocked) are revoked first. Where a relay is not read, the line of one that ran out unjoined, as far as
   * we know, reads ended; the invite is kept until the relay says who joined (a member we did not hear of can be
   * revoked, and its line then reads joined). Blocking (the relay's calls): a worker.
   */
  void Check();
  /**
   * The relays of our invites to `relay_id` and/or of `invitee` (none: any), read as Check reads them, each relay at
   * most once per kReadAgainMs: the app looked (its relay's invites, the chat with the invitee). Blocking: a worker.
   */
  void Read(const std::optional<RelayId>& relay_id, const std::optional<std::string>& invitee);
  /**
   * What our relay `relay_id` holds, applied to our invites there: a member's (or the owner's) is joined; a revoked
   * one's ends, unless the invite is newer than that registration (invited again since); one not listed that ran out
   * unjoined ends.
   */
  void Apply(const RelayId& relay_id, const NodeRelayMembers& members);
  /**
   * An opening of ours another device of ours sent (its sent copy, filed here): the invite it carries is kept as ours
   * (IssuedInvite, derived from the row, never synced), so this device reads its line as the sender does.
   */
  void OnOwnOpening(const relay_invite::Opening& opening);
  /**
   * An opening from `sender` (its verified account). `message` is it as it will be stored: the opening of an invite to
   * us is marked ours to answer there (Join / Not now).
   */
  Roe<void> OnOpening(const relay_invite::Opening& opening, const std::string& sender, ThreadMessage& message);
  /**
   * Joins the relay of the invite we hold to `relay_id`: refused (kInviteEnded) when the invite ran out or the relay
   * no longer takes it (stale-safe), and its line then says ended (not the line of an earlier one we are in by, while
   * we are); else the relay is added and the line says joined.
   */
  Roe<void> Join(const RelayId& relay_id);
  /** "Not now" on our invite to `relay_id`: hidden on this device, nobody told. One to a relay we added stays. */
  Roe<void> NotNow(const RelayId& relay_id);
  /**
   * Another account's relay `relay_id` says the owner revoked us (`"membership": "revoked"`): the relay goes at once,
   * as for a provider's `receipt_revoked`, and the line of the invite we are in by says ended. Only for a relay that
   * took our registration since we added it, and no word on a newer invite: `through` is
   * OurNodeRelaysList::RevokedThrough when the relay was asked, and nothing goes when it is another by now (the relay
   * took a registration of ours since; asked again, it says what it holds). Applied again to the same effect; when it
   * returns, a word being applied by another thread is applied too. Not from `drop_relay`.
   */
  void Revoked(const RelayId& relay_id, std::optional<int64_t> through);
  /** Invites we hold to relays we have not added, not run out, and not put off here ("Not now"). */
  std::vector<ReceivedInvite> Pending() const;
  /** Who holds an invite of ours to `relay_id`, joined or waiting (listed here or not); not one that ran out unjoined. */
  std::vector<IssuedInvite> IssuedTo(const RelayId& relay_id) const;

  /** An Invite waits for a Revoke before it no longer than this. */
  static constexpr std::chrono::milliseconds kRevokeWait{30 * 1000};
  /** An Invite while a Revoke of theirs there is still not answered after kRevokeWait: the Error's message. */
  static constexpr char kRevokeUnderWay[] = "relay_revoke_under_way";
  /** A relay whose invites the app looked at is read again no sooner than this. */
  static constexpr int64_t kReadAgainMs = 3LL * 60 * 1000;
  /** A Join of an invite that ended (ran out, revoked, or no longer taken by the relay): the Error's message. */
  static constexpr char kInviteEnded[] = "relay_invite_ended";
  /** No invite to answer (NodeRelaysWorkflow::kNoInvite). */
  static constexpr char kNoInvite[] = "relay_invite_none";

private:
  int64_t Now() const;
  std::string Ours() const;
  /**
   * The time a word of ours that replaces one of `last` is signed at: our clock, and later than `last` when the clock
   * is behind it by no more than what a relay allows (kRelayInviteClockSkewMs; a later word no relay would take).
   */
  int64_t StampAfter(std::optional<int64_t> last) const;
  /** A fresh invite of ours: signed at `at_ms`, `kMaxRelayInviteLifetimeMs` long. */
  Roe<RelayInvite> Issue(const RelayId& relay_id, const std::string& invitee, int64_t at_ms) const;
  Roe<RelayInvite> CheckInvite(const relay_invite::Opening& opening, const std::string& sender) const;
  /** Reads the relays of the invites `which` picks (`throttled`: not one read within kReadAgainMs). */
  void ReadAt(const std::function<bool(const IssuedInvite&)>& which, bool throttled);
  /**
   * The invites in `issued` of `provider`, its owner, to `relay_id` ended: their lines read ended, and the one we hold
   * is dropped when it was issued at `issued.through` or before. A newer one we hold was not what was judged: it stays.
   */
  void Ended(const RelayId& relay_id, const std::string& provider, const relay_invite::IssuedSpan& issued);
  /** The relay answered (`told`), or not, a revoke of `judged`: told, it and older ones end. A newer one stays. */
  Roe<void> EndRevoked(const IssuedInvite& judged, bool told);
  /** `relay_id` was not read: the lines of our invites there that ran out unjoined read ended. */
  void EndLinesRunOut(const RelayId& relay_id);
  void Mark(const std::string& account, const RelayId& relay_id, const std::string& invitee,
            const relay_invite::IssuedSpan& issued, relay_invite::LineState state) const;
  void Changed() const;

  OurNodeRelaysStore& store_;
  Ports ports_;
  std::chrono::milliseconds revoke_wait_;
  std::mutex mu_;
  /** One Revoked at a time, from its look at the list until the relay went: taken before mu_ and the list's own. */
  std::mutex revoked_mu_;
  /** Revokes on their way, by relay (its id hex) and invitee; `revoked_` is told as each is answered. */
  std::map<std::pair<std::string, std::string>, int> revoking_;
  std::condition_variable revoked_;
  /** When the last revoke of each was signed (Unix ms), by relay (its id hex) and invitee: in memory. */
  std::map<std::pair<std::string, std::string>, int64_t> revoke_signed_at_;
  /** When each relay (its id hex) was last read (Unix ms): in memory. */
  std::map<std::string, int64_t> read_at_;
};

} // namespace pp::delivery
