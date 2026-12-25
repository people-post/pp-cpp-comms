#include "calls/CallSessionQueries.h"
#include "calls/CallSessionLogic.h"

#include "calls/SoftMigrateLogic.h"

#include "calls/types/Names.h"

namespace pp::calls {
namespace call_queries {

Roe<CallRosterDetail> RosterDetail(const ICallSessionReader& sessions, const std::string& call_id) {
  auto session = sessions.LoadSession(call_id);
  if (!session || !session->has_value()) {
    return Error("Call session not found");
  }
  auto participants = sessions.ListParticipants(call_id);
  if (!participants) {
    return participants.error();
  }
  CallRosterDetail detail;
  detail.call_id = call_id;
  detail.media_epoch = (*session)->media_epoch;
  for (const CallParticipant& row : *participants) {
    CallRosterEntry entry;
    entry.identity = row.identity;
    entry.state = row.state;
    entry.audio_muted = row.media.audio_muted;
    entry.video_enabled = row.media.video_enabled;
    entry.on_hold = row.media.on_hold;
    entry.video_paused = row.media.video_paused;
    entry.brought_by = row.brought_by;
    entry.joined_at = row.joined_at;
    detail.participants.push_back(std::move(entry));
  }
  return detail;
}

Roe<std::optional<CallParticipant>> FirstRemoteParticipant(const ICallSessionReader& sessions,
                                                           const std::string& call_id,
                                                           const std::string& local_identity) {
  auto participants = sessions.ListParticipants(call_id);
  if (!participants) {
    return participants.error();
  }
  for (const CallParticipant& row : *participants) {
    if (row.identity != local_identity && !row.identity.empty()) {
      return std::optional<CallParticipant>{row};
    }
  }
  return std::optional<CallParticipant>{};
}

Roe<std::vector<CallParticipant>> JoinedParticipants(const ICallSessionReader& sessions, const std::string& call_id) {
  auto participants = sessions.ListParticipants(call_id);
  if (!participants) {
    return participants.error();
  }
  std::vector<CallParticipant> joined;
  joined.reserve(participants->size());
  for (const CallParticipant& row : *participants) {
    if (row.state == CallParticipantState::Joined) {
      joined.push_back(row);
    }
  }
  return joined;
}

std::vector<std::string> JoinedRemoteIdentities(const ICallSessionReader& sessions, const std::string& call_id,
                                                const std::string& local_identity) {
  std::vector<std::string> out;
  if (auto joined = JoinedParticipants(sessions, call_id)) {
    for (const CallParticipant& p : *joined) {
      if (!p.identity.empty() && p.identity != local_identity) {
        out.push_back(p.identity);
      }
    }
  }
  return out;
}

Roe<bool> AwaitingExplicitAnswer(const ICallSessionReader& sessions, const std::string& call_id) {
  auto participants = sessions.ListParticipants(call_id);
  if (!participants) {
    return participants.error();
  }
  for (const CallParticipant& p : *participants) {
    auto invite = sessions.LoadPendingInvite(call_id, p.identity);
    if (invite && invite->has_value() && (*invite)->status == "accepted_implicit") {
      return true;
    }
  }
  return false;
}

bool AwaitsOwnInviteeAccept(const ICallSessionReader& sessions, const std::string& call_id,
                            const std::string& local_identity) {
  for (const std::string& identity : JoinedRemoteIdentities(sessions, call_id, local_identity)) {
    auto invite = sessions.LoadPendingInvite(call_id, identity);
    // Inbound CallAccept marks the row "accepted" before the topology sees the join.
    if (invite && invite->has_value() && (*invite)->inviter_identity == local_identity &&
        (*invite)->status == "pending") {
      return true;
    }
  }
  return false;
}

std::string GroupOwner(const ICallSessionReader& sessions, const std::string& call_id) {
  auto joined = JoinedParticipants(sessions, call_id);
  if (!joined) {
    return {};
  }
  std::vector<SoftMigrateJoinedPeer> peers;
  peers.reserve(joined->size());
  for (const CallParticipant& p : *joined) {
    SoftMigrateJoinedPeer peer;
    peer.identity = p.identity;
    peer.joined_at = p.joined_at;
    peers.push_back(std::move(peer));
  }
  return SelectCallInitiator(peers);
}

bool IsStickyInitiator(const ICallSessionReader& sessions, const std::string& call_id,
                       const std::string& local_identity) {
  const std::string owner = GroupOwner(sessions, call_id);
  return !owner.empty() && owner == local_identity;
}

bool InLiveCallWith(const ICallSessionReader& sessions, const std::string& local_identity, const std::string& call_id,
                    const std::string& identity) {
  if (call_id.empty() || local_identity.empty() || identity.empty() || identity == local_identity) {
    return false;
  }
  auto session = sessions.LoadSession(call_id);
  if (!session || !session->has_value() || (*session)->state == CallSessionState::Ended) {
    return false;
  }
  const auto joined = [&](const std::string& who) {
    auto row = sessions.FindParticipant(call_id, who);
    return row && row->has_value() && (*row)->state == CallParticipantState::Joined;
  };
  return joined(local_identity) && joined(identity);
}

bool SenderIsInCall(const ICallSessionReader& sessions, const std::string& call_id,
                    const std::string& sender_identity) {
  if (call_id.empty() || sender_identity.empty()) {
    return false;
  }
  auto participant = sessions.FindParticipant(call_id, sender_identity);
  if (!participant || !participant->has_value()) {
    return false;
  }
  switch ((*participant)->state) {
    case CallParticipantState::Invited:
    case CallParticipantState::Ringing:
    case CallParticipantState::Joined:
      return true;
    case CallParticipantState::Left:
    case CallParticipantState::Declined:
    case CallParticipantState::Missed:
    case CallParticipantState::Removed:
      return false;
  }
  return false;
}

bool SenderIsJoined(const ICallSessionReader& sessions, const std::string& call_id,
                    const std::string& sender_identity) {
  if (call_id.empty() || sender_identity.empty()) {
    return false;
  }
  auto participant = sessions.FindParticipant(call_id, sender_identity);
  return participant && participant->has_value() && (*participant)->state == CallParticipantState::Joined;
}

bool SenderMayJoin(const ICallSessionReader& sessions, const std::string& call_id, const std::string& sender_identity) {
  if (call_id.empty() || sender_identity.empty()) {
    return false;
  }
  auto session = sessions.LoadSession(call_id);
  if (!session || !session->has_value() || !(*session)->origin_group_id || (*session)->origin_group_id->empty()) {
    return false;
  }
  if ((*session)->initiator_identity == sender_identity) {
    return true;
  }
  auto participant = sessions.FindParticipant(call_id, sender_identity);
  return participant && participant->has_value();
}

std::optional<CallSession> JoinableGroupCall(const ICallSessionReader& sessions, const std::string& group_id,
                                             const std::string& local_identity, const int64_t now_ms) {
  if (group_id.empty() || local_identity.empty()) {
    return std::nullopt;
  }
  auto calls = sessions.ListSessionsForGroup(group_id);
  if (!calls) {
    return std::nullopt;
  }
  for (const CallSession& call : *calls) {
    if (call.created_at > 0 && now_ms - call.created_at > kJoinableGroupCallMs) {
      break; // newest first: the rest are older still
    }
    auto participants = sessions.ListParticipants(call.call_id);
    if (!participants) {
      continue;
    }
    bool offered_and_out = false;
    bool someone_in = false;
    for (const CallParticipant& row : *participants) {
      if (row.identity == local_identity) {
        offered_and_out = row.state == CallParticipantState::Declined || row.state == CallParticipantState::Missed ||
                          row.state == CallParticipantState::Left;
      } else if (row.state == CallParticipantState::Joined) {
        someone_in = true;
      }
    }
    if (offered_and_out && someone_in) {
      return call;
    }
  }
  return std::nullopt;
}

namespace {

bool Unanswered(const CallParticipantState state) {
  return state == CallParticipantState::Invited || state == CallParticipantState::Ringing;
}

bool GroupCall(const CallSession& session) {
  return session.origin_group_id && !session.origin_group_id->empty();
}

} // namespace

namespace {

/** Our 1:1 call to `peer` (nobody else in it) whose `peer` participant is in a state `want` accepts. */
template <typename Want>
std::optional<CallSession> OurOneToOneCallTo(const ICallSessionReader& sessions, const std::string& peer,
                                             const std::string& local_identity, const std::string& except_call_id,
                                             const Want& want) {
  auto active = sessions.ListActiveSessions();
  if (!active) {
    return std::nullopt;
  }
  for (const CallSession& session : *active) {
    if (session.call_id == except_call_id || session.initiator_identity != local_identity || GroupCall(session)) {
      continue;
    }
    auto participants = sessions.ListParticipants(session.call_id);
    if (!participants) {
      continue;
    }
    bool peer_matches = false;
    bool others = false;
    for (const CallParticipant& participant : *participants) {
      if (participant.identity == peer) {
        peer_matches = want(participant.state);
      } else if (participant.identity != local_identity) {
        others = true;
      }
    }
    if (peer_matches && !others) {
      return session;
    }
  }
  return std::nullopt;
}

} // namespace

std::optional<CallSession> OurUnansweredCallTo(const ICallSessionReader& sessions, const std::string& peer,
                                               const std::string& local_identity, const std::string& except_call_id) {
  return OurOneToOneCallTo(sessions, peer, local_identity, except_call_id, Unanswered);
}

std::optional<CallSession> OurAnsweredCallTo(const ICallSessionReader& sessions, const std::string& peer,
                                             const std::string& local_identity, const std::string& except_call_id) {
  return OurOneToOneCallTo(sessions, peer, local_identity, except_call_id,
                           [](const CallParticipantState state) { return state == CallParticipantState::Joined; });
}

std::optional<CallSession> OurUnansweredGroupCall(const ICallSessionReader& sessions, const std::string& group_id,
                                                  const std::string& local_identity,
                                                  const std::string& except_call_id) {
  auto active = sessions.ListActiveSessions();
  if (!active || group_id.empty()) {
    return std::nullopt;
  }
  for (const CallSession& session : *active) {
    if (session.call_id == except_call_id || session.initiator_identity != local_identity ||
        session.origin_group_id != group_id) {
      continue;
    }
    auto joined = JoinedRemoteIdentities(sessions, session.call_id, local_identity);
    if (joined.empty()) {
      return session;
    }
  }
  return std::nullopt;
}

std::optional<CallSession> OurAnsweredGroupCall(const ICallSessionReader& sessions, const std::string& group_id,
                                                const std::string& local_identity, const std::string& except_call_id) {
  auto active = sessions.ListActiveSessions();
  if (!active || group_id.empty()) {
    return std::nullopt;
  }
  for (const CallSession& session : *active) {
    if (session.call_id == except_call_id || session.initiator_identity != local_identity ||
        session.origin_group_id != group_id) {
      continue;
    }
    if (!JoinedRemoteIdentities(sessions, session.call_id, local_identity).empty()) {
      return session;
    }
  }
  return std::nullopt;
}

bool PeerStillToAnswerOurCall(const ICallSessionReader& sessions, const std::string& call_id, const std::string& peer,
                              const std::string& local_identity) {
  auto session = sessions.LoadSession(call_id);
  if (!session || !session->has_value() || (*session)->state == CallSessionState::Ended) {
    return false;
  }
  auto participants = sessions.ListParticipants(call_id);
  if (!participants || participants->size() != 2) {
    return false;
  }
  bool local_joined = false;
  bool peer_pending = false;
  for (const CallParticipant& p : *participants) {
    if (p.identity == local_identity) {
      local_joined = p.state == CallParticipantState::Joined;
    } else if (p.identity == peer) {
      peer_pending = Unanswered(p.state);
    }
  }
  return local_joined && peer_pending;
}

std::vector<RecentCall> RecentCalls(const ICallSessionReader& sessions, const std::string& local_identity,
                                    const size_t limit) {
  std::vector<RecentCall> calls;
  auto listed = sessions.ListRecentSessions(limit);
  if (!listed) {
    return calls;
  }
  for (const CallSession& session : *listed) {
    RecentCall call;
    call.call_id = session.call_id;
    call.thread_id = session.origin_thread_id.value_or("");
    call.video = session.media_mode == CallMediaMode::Video;
    call.group = session.origin_group_id.has_value();
    call.incoming = !session.initiator_identity.empty() && session.initiator_identity != local_identity;
    call.at_ms = session.created_at;
    if (call.incoming && session.state == CallSessionState::Ended) {
      auto self = sessions.FindParticipant(session.call_id, local_identity);
      if (self && self->has_value()) {
        const CallParticipant& row = **self;
        const bool unanswered = row.state == CallParticipantState::Invited ||
                                row.state == CallParticipantState::Ringing || row.state == CallParticipantState::Missed;
        call.missed = unanswered && !row.joined_at.has_value();
      }
    }
    calls.push_back(std::move(call));
  }
  return calls;
}

} // namespace call_queries

namespace {

/** `local_identity` rang `identity` into the call and waits for the answer. */
bool RungByUs(const ICallSessionStore& sessions, const std::string& call_id, const std::string& identity,
              const std::string& local_identity) {
  auto invite = sessions.LoadPendingInvite(call_id, identity);
  return invite && invite->has_value() && (*invite)->status == "pending" &&
         (*invite)->inviter_identity == local_identity &&
         !CallSessionLogic::IsInviteExpired(**invite, util::NowUnixMs());
}

} // namespace

Roe<CallRosterApplied> ApplyCallRosterToStore(const ICallSessionStore& sessions, const CallRosterDetail& roster,
                                              const std::string& local_identity, const std::string& sender_identity,
                                              const bool with_its_key) {
  CallRosterApplied applied;
  // Someone not joined here yet (their accept reaches only who invited them) says one thing by a roster: that they are
  // in. The others' rows are the word of someone joined.
  const bool own_row_only =
      !sender_identity.empty() && !call_queries::SenderIsJoined(sessions, roster.call_id, sender_identity);
  bool coordinators = false; // MC003 4: the key's coordinator's roster, recognised by what it carries
  if (auto session = sessions.LoadSession(roster.call_id); !own_row_only && session && session->has_value()) {
    std::vector<std::string> joined;
    for (const CallRosterEntry& entry : roster.participants) {
      if (entry.state == CallParticipantState::Joined) {
        joined.push_back(entry.identity);
      }
    }
    coordinators = !sender_identity.empty() && (with_its_key || roster.media_epoch >= (*session)->media_epoch) &&
                   CallSessionLogic::SelectEpochCoordinator(joined) == sender_identity;
  }
  for (const CallRosterEntry& entry : roster.participants) {
    if (entry.identity.empty() || (own_row_only && entry.identity != sender_identity)) {
      continue;
    }
    if (auto held = sessions.FindParticipant(roster.call_id, entry.identity);
        held && held->has_value() && (*held)->state == CallParticipantState::Removed) {
      continue; // taken out of the call here: no roster brings them back, only a fresh invite
    }
    if (!local_identity.empty() && entry.identity == local_identity) {
      if (entry.joined_at) {
        if (auto own = sessions.FindParticipant(roster.call_id, entry.identity);
            own && own->has_value() && (*own)->joined_at != entry.joined_at) {
          CallParticipant stamped = **own;
          stamped.joined_at = entry.joined_at;
          (void)sessions.UpsertParticipant(stamped);
        }
      }
      continue;
    }
    if (entry.state == CallParticipantState::Joined || entry.state == CallParticipantState::Ringing ||
        entry.state == CallParticipantState::Invited) {
      if (auto existing = sessions.FindParticipant(roster.call_id, entry.identity); existing && existing->has_value()) {
        const CallParticipantState prior = (*existing)->state;
        // V053: joined again — the one who let them in stamped a join newer than the one we know
        // (who left had joined: a stale roster carries that old stamp). Who declined or missed never
        // joined, so no stale roster lists them joined.
        const bool rejoined =
            entry.state == CallParticipantState::Joined && entry.joined_at &&
            (prior == CallParticipantState::Left ? (*existing)->joined_at && *entry.joined_at > *(*existing)->joined_at
                                                 : true);
        if (!rejoined && (prior == CallParticipantState::Left || prior == CallParticipantState::Declined ||
                          prior == CallParticipantState::Missed)) {
          continue;
        }
        // A joiner's roster still lists earlier invitees as Ringing: a peer that accepted stays
        // Joined (SoftMigrate N≥3 and the in-call UI depend on it); its media follows.
        if (prior == CallParticipantState::Joined &&
            (entry.state == CallParticipantState::Ringing || entry.state == CallParticipantState::Invited)) {
          CallParticipant keep = **existing;
          keep.media.audio_muted = entry.audio_muted;
          keep.media.video_enabled = entry.video_enabled;
          keep.media.on_hold = entry.on_hold;
          keep.media.video_paused = entry.video_paused;
          (void)sessions.UpsertParticipant(keep);
          continue;
        }
      }
    }
    if (entry.state == CallParticipantState::Left || entry.state == CallParticipantState::Declined ||
        entry.state == CallParticipantState::Missed) {
      auto existing = sessions.FindParticipant(roster.call_id, entry.identity);
      const bool joined_here = existing && existing->has_value() && (*existing)->state == CallParticipantState::Joined;
      const bool own_word = entry.identity == sender_identity;
      // Someone this device rang back in since: what a roster says of them is about before that ring.
      const bool rung_since = !joined_here && RungByUs(sessions, roster.call_id, entry.identity, local_identity);
      const bool coordinator_left = coordinators && !rung_since;
      const bool older_join =
          joined_here && entry.joined_at && (*existing)->joined_at && *entry.joined_at < *(*existing)->joined_at;
      // MC003 1: a Left is its own word or the coordinator's, whatever this device holds of them (taken while they
      // still ring here, it would refuse their own accept that follows). Declined and Missed, a ring's outcomes the
      // others relay, are not of one who is in (they leave, they do not decline) nor of our ring that still waits: its
      // answer comes to us, and their own roster may be older than their asking to join.
      const bool may =
          entry.state == CallParticipantState::Left ? own_word || coordinator_left : !joined_here && !rung_since;
      if (!may || older_join) {
        applied.demotions_refused.push_back(entry.identity);
        continue;
      }
      if (joined_here && entry.state == CallParticipantState::Left && !own_word) {
        applied.marked_gone.push_back(entry.identity);
      }
    }
    CallParticipant participant;
    participant.call_id = roster.call_id;
    participant.identity = entry.identity;
    participant.state = entry.state;
    participant.media.audio_muted = entry.audio_muted;
    participant.media.video_enabled = entry.video_enabled;
    participant.media.on_hold = entry.on_hold;
    participant.media.video_paused = entry.video_paused;
    participant.brought_by = entry.brought_by;
    participant.joined_at = entry.joined_at;
    (void)sessions.UpsertParticipant(participant);
  }
  return applied;
}

} // namespace pp::calls
