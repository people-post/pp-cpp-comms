#include "delivery/types/SystemControl.h"

#include <algorithm>
#include <utility>
#include "delivery/types/Names.h"

namespace pp::delivery {

bool KeptAWeek(const std::string_view control_type) {
  return control_type == kDeviceFeaturesControlType || control_type == kFileAskControlType ||
         control_type == kFileOfferControlType;
}

void SystemControlRegistry::Bind(SystemControlFamily family) {
  // The relay keeps lane records kControlLaneRelayTtlMs (the week-kept types a week): a family cannot wait longer.
  family.lane_max_age_ms =
      std::min(family.lane_max_age_ms, family.week_lane ? kWeekLaneMaxAgeMs : kControlLaneRelayTtlMs);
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
  const auto family = Find(message);
  return family && family->quiet && family->quiet(message);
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
