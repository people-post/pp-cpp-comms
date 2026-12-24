#include "calls/CallKeyAuthority.h"

#include "calls/CallSessionLogic.h"

#include <algorithm>
#include <utility>
#include "calls/types/Names.h"

namespace pp::calls {

namespace {

bool Contains(const std::vector<std::string>& identities, const std::string& who) {
  return std::find(identities.begin(), identities.end(), who) != identities.end();
}

} // namespace

CallKeyAuthority::KeyDigest CallKeyAuthority::DigestOf(const ByteVector& key) {
  return pp::crypto::Sha256::Hash(key);
}

void CallKeyAuthority::Hold(const uint32_t epoch, const ByteVector& key, const std::string& issuer,
                            std::set<std::string> without) {
  const KeyDigest digest = DigestOf(key);
  if (held_.key && held_.key != digest) {
    retired_.insert(*held_.key);
  }
  held_ = Held{epoch, digest, issuer, std::move(without)};
  // What it was made without is no longer owed; a device that departed from someone who stays has no name, and any new
  // key settles it.
  std::erase_if(due_, [this](const auto& due) { return due.first.empty() || held_.without.contains(due.first); });
}

void CallKeyAuthority::EndStay() {
  if (held_.key) {
    retired_.insert(*held_.key);
  }
  held_ = {};
  waiting_.clear();
  due_.clear();
  marked_by_.clear();
}

void CallKeyAuthority::KeepKey(CallKeyOffer offer, const int64_t now_ms) {
  Waiting& waiting = waiting_[offer.sender];
  waiting.offer = std::move(offer);
  waiting.offer_at_ms = now_ms;
}

void CallKeyAuthority::KeepRoster(const std::string& sender, const CallRosterDetail& roster, const int64_t now_ms) {
  Waiting& waiting = waiting_[sender];
  if (waiting.roster && waiting.roster->media_epoch > roster.media_epoch &&
      now_ms - waiting.roster_at_ms <= kPairWaitMs) {
    return; // the one that waits for its key is the later one: this came late
  }
  waiting.roster = roster;
  waiting.roster_at_ms = now_ms;
}

std::optional<CallKeyPair> CallKeyAuthority::PairFrom(const std::string& sender, const int64_t now_ms) const {
  const auto it = waiting_.find(sender);
  if (it == waiting_.end() || !it->second.offer || !it->second.roster ||
      it->second.offer->epoch != it->second.roster->media_epoch ||
      now_ms - std::min(it->second.offer_at_ms, it->second.roster_at_ms) > kPairWaitMs) {
    return std::nullopt;
  }
  return CallKeyPair{*it->second.offer, *it->second.roster};
}

void CallKeyAuthority::DropPair(const std::string& sender) {
  waiting_.erase(sender);
}

bool CallKeyAuthority::IsNew(const ByteVector& key) const {
  const KeyDigest digest = DigestOf(key);
  return digest != held_.key && !retired_.contains(digest);
}

CallKeyAuthority::Verdict CallKeyAuthority::Judge(const CallKeyOffer& offer,
                                                  const std::vector<std::string>& joined) const {
  if (offer.key.empty() || !Contains(joined, offer.sender)) {
    return Verdict::Refuse;
  }
  if (held_.key == DigestOf(offer.key)) {
    return Verdict::Same;
  }
  if (!IsNew(offer.key)) {
    return Verdict::Refuse;
  }
  if (!Holds()) {
    return Verdict::Take;
  }
  if (offer.epoch > held_.epoch && offer.epoch - held_.epoch > kMaxEpochAhead) {
    return Verdict::Refuse;
  }
  const bool newer = offer.epoch > held_.epoch;
  if (CallSessionLogic::SelectEpochCoordinator(joined) == offer.sender) {
    const bool issuer_gives_way =
        !held_.issuer.empty() && (!Contains(joined, held_.issuer) || held_.issuer > offer.sender);
    return newer || issuer_gives_way ? Verdict::Take : Verdict::Refuse;
  }
  return newer && offer.sender == held_.issuer ? Verdict::Take : Verdict::Refuse;
}

void CallKeyAuthority::NoteSame(const std::string& sender, const std::vector<std::string>& joined) {
  if (held_.issuer.empty() || !Contains(joined, held_.issuer) || sender < held_.issuer) {
    held_.issuer = sender;
  }
}

void CallKeyAuthority::NoteDeparted(const std::string& who, const int64_t now_ms) {
  if (!who.empty() && held_.without.contains(who)) {
    return; // the key held was made without them already
  }
  due_.emplace(who, now_ms); // each counts from its own departure
}

void CallKeyAuthority::NoteJoined(const std::string& who) {
  held_.without.erase(who);
  due_.erase(who);
  marked_by_.erase(who);
}

void CallKeyAuthority::RestartDue(const int64_t now_ms) {
  for (auto& [who, at_ms] : due_) {
    at_ms = now_ms;
  }
}

std::optional<int64_t> CallKeyAuthority::DueSince() const {
  std::optional<int64_t> since;
  for (const auto& [who, at_ms] : due_) {
    since = since ? std::min(*since, at_ms) : at_ms;
  }
  return since;
}

std::vector<std::string> CallKeyAuthority::MarkedBy(const std::string& by) {
  std::vector<std::string> back;
  for (auto it = marked_by_.begin(); it != marked_by_.end();) {
    if (it->second.contains(by)) {
      back.push_back(it->first);
      it = marked_by_.erase(it);
    } else {
      ++it;
    }
  }
  return back;
}

} // namespace pp::calls
