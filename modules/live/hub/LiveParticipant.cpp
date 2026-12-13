#include "live/hub/LiveParticipant.h"

#include "live/types/MediaRelayStream.h"

#include <utility>
#include "live/types/Names.h"

namespace pp::live {

LiveParticipant::LiveParticipant(LiveParticipantId id, const LiveRole role)
    : id_(std::move(id)), role_(role), stream_id_(PublisherStreamIdForIdentity(id_)) {}

const LiveParticipant& LiveParticipants::Admit(const LiveParticipantId& who, const LiveRole role) {
  auto [it, added] = table_.try_emplace(who, who, role);
  if (!added) {
    it->second.in_session_ = true;
    it->second.role_ = role;
  }
  return it->second;
}

Roe<void> LiveParticipants::SetIdentityKey(const LiveParticipantId& who, ByteVector public_key) {
  auto it = table_.find(who);
  if (it == table_.end()) {
    return Error("no participant " + who + " to give an identity key");
  }
  if (public_key.empty()) {
    return Error("an empty identity key for " + who);
  }
  ByteVector& held = it->second.identity_key_;
  if (!held.empty() && held != public_key) {
    return Error("a second identity key for " + who + " refused"); // nobody takes over an admitted id by announcing
  }
  held = std::move(public_key);
  return {};
}

bool LiveParticipants::Remove(const LiveParticipantId& who) {
  auto it = table_.find(who);
  if (it == table_.end()) {
    return false;
  }
  if (it->second.clock_.watched) {
    it->second.in_session_ = false; // its leave is the liveness step's to report
    return false;
  }
  const bool was_in = it->second.in_session_;
  table_.erase(it);
  return was_in;
}

void LiveParticipants::Forget(const LiveParticipantId& who) {
  auto it = table_.find(who);
  if (it == table_.end()) {
    return;
  }
  if (!it->second.in_session_) {
    table_.erase(it);
    return;
  }
  it->second.clock_.Reset();
}

void LiveParticipants::ResetClocks() {
  for (auto it = table_.begin(); it != table_.end();) {
    if (!it->second.in_session_) {
      it = table_.erase(it);
      continue;
    }
    it->second.clock_.Reset();
    ++it;
  }
}

void LiveParticipants::SetSenderState(const LiveParticipantId& who, const LiveSenderState& sender) {
  if (auto it = table_.find(who); it != table_.end()) {
    it->second.sender_ = sender;
  }
}

void LiveParticipants::ApplyLivenessStep(const ParticipantLivenessStep& step) {
  for (const auto& [who, clock] : step.clocks) {
    if (auto it = table_.find(who); it != table_.end()) {
      it->second.clock_ = clock;
    }
  }
  for (const std::string& who : step.left) {
    Forget(who); // reported left: a departed participant goes from the table
  }
}

const LiveParticipant* LiveParticipants::Find(const LiveParticipantId& who) const {
  auto it = table_.find(who);
  return it == table_.end() ? nullptr : &it->second;
}

const LiveParticipant* LiveParticipants::FindByStream(const uint32_t stream_id) const {
  for (const auto& [id, participant] : table_) {
    if (participant.in_session_ && participant.stream_id_ == stream_id) {
      return &participant;
    }
  }
  return nullptr;
}

std::vector<const LiveParticipant*> LiveParticipants::InSession() const {
  std::vector<const LiveParticipant*> out;
  for (const auto& [id, participant] : table_) {
    if (participant.in_session_) {
      out.push_back(&participant);
    }
  }
  return out;
}

std::vector<const LiveParticipant*> LiveParticipants::Departed() const {
  std::vector<const LiveParticipant*> out;
  for (const auto& [id, participant] : table_) {
    if (!participant.in_session_) {
      out.push_back(&participant);
    }
  }
  return out;
}

size_t LiveParticipants::CountInSession() const {
  size_t n = 0;
  for (const auto& [id, participant] : table_) {
    n += participant.in_session_ ? 1 : 0;
  }
  return n;
}

} // namespace pp::live
