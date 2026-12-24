#pragma once

#include "calls/ICallSessionStore.h"
#include "calls/CallTypes.h"

#include "common/Error.h"

#include <optional>
#include <string>
#include <vector>
#include "calls/types/Names.h"

namespace pp::calls {

/**
 * What a call's stored session and participants say: the reads the session manager, the topology and
 * the workflow share. Over the store only; no side effects.
 */
namespace call_queries {

/** The call's roster as a CallRoster carries it (participants, their media, the media epoch). */
Roe<CallRosterDetail> RosterDetail(const ICallSessionReader& sessions, const std::string& call_id);

/** The first participant that is not `local_identity` (a 1:1 call's peer); none if there is none. */
Roe<std::optional<CallParticipant>> FirstRemoteParticipant(const ICallSessionReader& sessions,
                                                           const std::string& call_id,
                                                           const std::string& local_identity);

/** Participants in state Joined. */
Roe<std::vector<CallParticipant>> JoinedParticipants(const ICallSessionReader& sessions, const std::string& call_id);

/** Identities of joined participants other than `local_identity` (empty on a store error). */
std::vector<std::string> JoinedRemoteIdentities(const ICallSessionReader& sessions, const std::string& call_id,
                                                const std::string& local_identity);

/** A participant whose invite was accepted implicitly: the call waits for their explicit answer. */
Roe<bool> AwaitingExplicitAnswer(const ICallSessionReader& sessions, const std::string& call_id);

/** A joined remote that `local_identity` invited has not accepted yet (its invite still pending). */
bool AwaitsOwnInviteeAccept(const ICallSessionReader& sessions, const std::string& call_id,
                            const std::string& local_identity);

/** The group's owner (V021, LS009 change 5): the earliest joiner (SelectCallInitiator); empty: no rows. */
std::string GroupOwner(const ICallSessionReader& sessions, const std::string& call_id);
/** `local_identity` is the call's sticky initiator (V021): the earliest joiner (SelectCallInitiator). */
bool IsStickyInitiator(const ICallSessionReader& sessions, const std::string& call_id,
                       const std::string& local_identity);

/**
 * `sender_identity` is in call `call_id`: a participant invited, ringing or joined, by the row held of them alone (who
 * placed the call is no exception). Controls other than an invite or a summary are taken only from them.
 */
bool SenderIsInCall(const ICallSessionReader& sessions, const std::string& call_id, const std::string& sender_identity);
/**
 * `sender_identity` is joined in call `call_id`, by the row held of them alone (who placed the call is no exception):
 * whose word moves the call's key.
 */
bool SenderIsJoined(const ICallSessionReader& sessions, const std::string& call_id, const std::string& sender_identity);

/**
 * This device (`local_identity`) is in the live call `call_id` right now and so is `identity`: the call has not ended
 * and both are Joined. What lets someone met in the call invite us to the group they made there.
 */
bool InLiveCallWith(const ICallSessionReader& sessions, const std::string& local_identity, const std::string& call_id,
                    const std::string& identity);

/**
 * V053: `sender_identity` may ask to join group call `call_id`: the call was offered to them (they
 * hold a participant row, in any state — declined, missed, left too) or they started it.
 */
bool SenderMayJoin(const ICallSessionReader& sessions, const std::string& call_id, const std::string& sender_identity);

/** How long a group call this device dropped out of stays joinable without word that it ended. */
inline constexpr int64_t kJoinableGroupCallMs = 6LL * 60 * 60 * 1000;

/**
 * V053: the newest call of group `group_id` this device may join: offered to it, it is not in it
 * (declined, missed, left), someone else was last known to be in it, and it started within
 * kJoinableGroupCallMs. Word that the call ended marks everyone left, so it is no longer joinable.
 */
std::optional<CallSession> JoinableGroupCall(const ICallSessionReader& sessions, const std::string& group_id,
                                             const std::string& local_identity, int64_t now_ms);

/**
 * Calling each other at once, after the merge: a 1:1 call this device placed to `peer` (not `except_call_id`, not a
 * group's) that `peer` has answered and nobody else is in — `peer`'s own call lost and gave way to it, and that call's
 * invite may still reach us after.
 */
std::optional<CallSession> OurAnsweredCallTo(const ICallSessionReader& sessions, const std::string& peer,
                                             const std::string& local_identity, const std::string& except_call_id);

/**
 * Calling each other at once: a 1:1 call this device placed to `peer` (not `except_call_id`, not a
 * group's) that `peer` has not answered yet and nobody else is in.
 */
std::optional<CallSession> OurUnansweredCallTo(const ICallSessionReader& sessions, const std::string& peer,
                                               const std::string& local_identity, const std::string& except_call_id);

/**
 * V053 after the merge: a call of `group_id` this device placed (not `except_call_id`) that someone has joined — a
 * crossing call of the group gave way to it, and that call's invite may still reach us after.
 */
std::optional<CallSession> OurAnsweredGroupCall(const ICallSessionReader& sessions, const std::string& group_id,
                                                const std::string& local_identity, const std::string& except_call_id);

/**
 * V053: two of a group calling it at once — a call of `group_id` this device placed (not
 * `except_call_id`) that nobody else has joined yet.
 */
std::optional<CallSession> OurUnansweredGroupCall(const ICallSessionReader& sessions, const std::string& group_id,
                                                  const std::string& local_identity, const std::string& except_call_id);

/**
 * B30: a 1:1 call we are in whose one remote, `peer`, is still invited or ringing (its call-media
 * hello arriving first is it accepting).
 */
bool PeerStillToAnswerOurCall(const ICallSessionReader& sessions, const std::string& call_id, const std::string& peer,
                              const std::string& local_identity);

/** One call of this device's history as the phone Home's Calls widget shows it. */
struct RecentCall {
  std::string call_id;
  /** This device's chat for the call (the DM or the group's); empty when the call has none. */
  std::string thread_id;
  bool video = false;
  bool group = false;
  /** Someone else started it. */
  bool incoming = false;
  /** Incoming, over, and never answered here (not joined, not declined). */
  bool missed = false;
  /** When it started, unix ms. */
  int64_t at_ms = 0;

  bool operator==(const RecentCall&) const = default;
};

/**
 * The newest calls (live broadcasts left out), newest first, at most `limit`. A call is missed when someone else
 * started it, it has ended, and `local_identity`'s own row never joined and did not decline (still invited or
 * ringing when it ended, or marked missed). Empty on a store error.
 */
std::vector<RecentCall> RecentCalls(const ICallSessionReader& sessions, const std::string& local_identity,
                                    size_t limit);

} // namespace call_queries

/** What ApplyCallRosterToStore left alone that the roster said: the joined rows it would have taken out. */
struct CallRosterApplied {
  std::vector<std::string> demotions_refused;
  /** Joined here until this roster, and Left by its sender's word about them (not their own). */
  std::vector<std::string> marked_gone;
};

/**
 * A peer's CallRoster applied to the stored participants. The sender's view of us is stale and only we
 * know our own media: of our own entry only the join stamp is taken (V050 stamps joins on the inviter's
 * clock). A stale fan-out does not resurrect a peer who left, declined or missed, nor demote a joined
 * one to ringing or invited (its media still updates). The media epoch does not follow a roster: a key moves it
 * (CallKeyAuthority).
 *
 * MC003: a roster takes a Joined row out only on the person's own word (the sender's own entry) or as the key's
 * coordinator's roster — its sender is the coordinator of the Joined it lists (the lowest identity) and its
 * `media_epoch` is not older than ours, or it came `with_its_key`, a new one — and a Left that names an older join than ours never ends a newer one.
 * Anything else it says about a Joined row is refused (returned, for the caller's log). A row that is not Joined may
 * still be moved to Declined, Missed or Left by any roster: that is how the others learn an invitee's answer.
 */
Roe<CallRosterApplied> ApplyCallRosterToStore(const ICallSessionStore& sessions, const CallRosterDetail& roster,
                                              const std::string& local_identity,
                                              const std::string& sender_identity = {}, bool with_its_key = false);

} // namespace pp::calls
