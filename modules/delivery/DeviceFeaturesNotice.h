#pragma once

#include "delivery/types/MessageRecordTypes.h"
#include "delivery/types/SystemControl.h"

#include "common/Error.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include "delivery/types/Names.h"

namespace pp::delivery {

/**
 * A device's features, told to the account's other devices on the control lane (projects/file-delivery DESIGN.md
 * § The notices): `device_features`, `{ device, features }` — the sending device's PeerId and its u32 bits
 * (core/people/DeviceFeatures.h). A device sends it when the newest card states its bits wrongly; the device that
 * issues the card writes them into the card's `device_features` entry. Kept a week (KeptAWeek): the main device may
 * be off for days.
 */
namespace device_features {

inline constexpr const char kFamily[] = "device_features";

struct Notice {
  /** The sending device's PeerId. */
  std::string device;
  uint32_t features = 0;

  bool operator==(const Notice&) const = default;
};

Roe<ThreadMessage> Build(const std::string& device, uint32_t features);
/** The notice `message` is; nullopt when it is not one; an error when it is a broken one. */
Roe<std::optional<Notice>> Parse(const ThreadMessage& message);
/**
 * Takes the notices off the control lane: `on_notice(notice, context)` (the envelope's verified sender account and
 * device are the context's; which account may send one is the receiver's to check). Applying one twice changes
 * nothing more (a week-lane family).
 */
SystemControlFamily MakeFamily(
    std::function<Roe<void>(const Notice& notice, const SystemControlContext& context)> on_notice);

} // namespace device_features
} // namespace pp::delivery
