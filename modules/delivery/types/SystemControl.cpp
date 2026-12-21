#include "delivery/types/SystemControl.h"

#include <algorithm>
#include <utility>
#include "delivery/types/Names.h"

namespace pp::delivery {

void DeclareKinds(SystemControlFamily& family, std::vector<std::string> kinds) {
  int64_t longest = 0;
  bool long_kept = false;
  for (const std::string& type : kinds) {
    const MessageKind* kind = FindMessageKind(type);
    if (kind == nullptr || (CarrierOf(*kind) != MessageCarrier::Lane && kind->line != MessageLine::Opening)) {
      continue; // undeclared (the registry test names it), or a stream kind: no lane age
    }
    longest = std::max(longest, AcceptedAgeMsOf(*kind));
    const int64_t tier = RelayTtlSecondsOf(*kind);
    long_kept = long_kept || tier == 0 || tier >= kDeviceListRelayTtlS;
  }
  if (longest > 0) {
    family.lane_max_age_ms = longest;
  }
  family.week_lane = long_kept;
  family.kinds = std::move(kinds);
}

void SystemControlRegistry::Bind(SystemControlFamily family) {
  // The relay keeps lane records kControlLaneRelayTtlMs (the week-kept types a week): a family cannot wait longer. A
  // family of declared kinds waits as they derive (DeclareKinds): one kept longer than a week waits its lifetime.
  if (family.kinds.empty()) {
    family.lane_max_age_ms =
        std::min(family.lane_max_age_ms, family.week_lane ? kWeekLaneMaxAgeMs : kControlLaneRelayTtlMs);
  }
  std::lock_guard<std::mutex> lock(mutex_);
  auto next = std::make_shared<Families>(*families_);
  auto same =
      std::find_if(next->begin(), next->end(), [&](const SystemControlFamily& f) { return f.name == family.name; });
  if (same != next->end()) {
    *same = std::move(family);
  } else {
    next->push_back(std::move(family));
  }
  families_ = std::move(next);
}

void SystemControlRegistry::Unbind(const std::string& name) {
  std::lock_guard<std::mutex> lock(mutex_);
  auto next = std::make_shared<Families>(*families_);
  next->erase(std::remove_if(next->begin(), next->end(), [&](const SystemControlFamily& f) { return f.name == name; }),
              next->end());
  families_ = std::move(next);
}

std::shared_ptr<const SystemControlRegistry::Families> SystemControlRegistry::Snapshot() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return families_;
}

std::optional<SystemControlFamily> SystemControlRegistry::Find(const ThreadMessage& message) const {
  if (message.content_type != ChatContentType::System) {
    return std::nullopt;
  }
  const auto families = Snapshot();
  for (const auto& family : *families) {
    if (family.owns && family.owns(message)) {
      return family;
    }
  }
  return std::nullopt;
}

bool SystemControlRegistry::OnLane(const ThreadMessage& message) const {
  const auto family = Find(message);
  return family && family->on_lane && family->on_lane(message);
}

bool SystemControlRegistry::Quiet(const ThreadMessage& message) const {
  if (QuietByKind(message)) {
    return true;
  }
  const auto family = Find(message);
  return family && family->quiet && family->quiet(message);
}

void SystemControlRegistry::SetSenderRules(SenderRulePorts rules) {
  auto shared = std::make_shared<const SenderRulePorts>(std::move(rules));
  std::lock_guard<std::mutex> lock(mutex_);
  rules_ = std::move(shared);
}

Roe<void> SystemControlRegistry::Admit(const SystemControlFamily& family, const ThreadMessage& message,
                                       const SystemControlContext& context) const {
  const MessageKind* kind = KindOf(message);
  if (kind == nullptr) {
    if (family.kinds.empty()) {
      return {};
    }
    return Error(family.name + ": a kind it does not declare");
  }
  std::shared_ptr<const SenderRulePorts> rules;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    rules = rules_;
  }
  const std::string& sender = context.sender_identity;
  if (kind->audience == MessageAudience::Both && rules && rules->own_account) {
    // Its audience holds our own devices too: another of ours tells us what it sent.
    if (const std::string own = rules->own_account(); !own.empty() && sender == own) {
      return {};
    }
  }
  // Fails closed: a rule whose port is not bound refuses (a composition that forgot it receives none of the kind).
  const auto unbound = [kind]() {
    return Error(std::string(kind->control_type) + ": its sender rule is not bound here");
  };
  switch (kind->sender) {
    case MessageSender::OwnAccount: {
      if (!rules || !rules->own_account) {
        return unbound();
      }
      const std::string own = rules->own_account();
      if (own.empty() || sender != own) {
        return Error(std::string(kind->control_type) + ": only our own devices send it");
      }
      return {};
    }
    case MessageSender::Contact:
      if (!rules || !rules->contact) {
        return unbound();
      }
      if (!rules->contact(sender)) {
        return Error(std::string(kind->control_type) + ": only a contact sends it");
      }
      return {};
    case MessageSender::Peer:
      if (!rules || !rules->peer) {
        return unbound();
      }
      if (!rules->peer(sender)) {
        return Error(std::string(kind->control_type) + ": only an account we share a chat with sends it");
      }
      return {};
    case MessageSender::NoOne:
      return Error(std::string(kind->control_type) + ": a local line, never received");
    case MessageSender::GroupMember:
    case MessageSender::CallParticipant:
    case MessageSender::AnyAccount:
      return {};
  }
  return {};
}

std::optional<std::string> SystemControlRegistry::LiveFamily() const {
  const auto families = Snapshot();
  for (const auto& family : *families) {
    if (family.live && family.live()) {
      return family.name;
    }
  }
  return std::nullopt;
}

} // namespace pp::delivery
