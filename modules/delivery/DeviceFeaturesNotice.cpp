#include "delivery/DeviceFeaturesNotice.h"

#include "common/Utilities.h"
#include "common/ValueJson.h"

#include <limits>
#include "delivery/types/Names.h"

namespace pp::delivery {
namespace device_features {

Roe<ThreadMessage> Build(const std::string& device, const uint32_t features) {
  if (device.empty()) {
    return Error("device features notice: no device");
  }
  Object detail;
  detail.set("device", device);
  detail.set("features", static_cast<int64_t>(features));
  Object payload;
  payload.set("control_type", kDeviceFeaturesControlType);
  payload.set("detail", DumpJson(detail)); // a system payload keeps only its type and one detail string
  ThreadMessage notice;
  notice.id = util::GenerateUuid();
  notice.content_type = ChatContentType::System;
  notice.text = "Device features";
  notice.payload_json = DumpJson(payload);
  notice.timestamp = util::NowUnixMs();
  return notice;
}

Roe<std::optional<Notice>> Parse(const ThreadMessage& message) {
  if (message.content_type != ChatContentType::System) {
    return std::optional<Notice>{};
  }
  auto payload = TryParseObject(message.payload_json);
  if (!payload || payload->getString("control_type").value_or("") != kDeviceFeaturesControlType) {
    return std::optional<Notice>{};
  }
  auto detail = TryParseObject(payload->getString("detail").value_or(""));
  if (!detail) {
    return Error("device features notice: malformed");
  }
  Notice notice;
  notice.device = detail->getString("device").value_or("");
  const auto features = detail->getIf<int64_t>("features");
  if (notice.device.empty() || !features || *features < 0 || *features > std::numeric_limits<uint32_t>::max()) {
    return Error("device features notice: malformed");
  }
  notice.features = static_cast<uint32_t>(*features);
  return std::optional<Notice>(std::move(notice));
}

SystemControlFamily MakeFamily(
    std::function<Roe<void>(const Notice& notice, const SystemControlContext& context)> on_notice) {
  const auto is_notice = [](const ThreadMessage& message) {
    auto parsed = Parse(message);
    return parsed && parsed->has_value();
  };
  SystemControlFamily family;
  family.name = kFamily;
  family.owns = is_notice;
  family.on_lane = is_notice;
  DeclareKinds(family, {kDeviceFeaturesControlType}); // a Fact to our own devices, kept a week
  family.apply = [on_notice = std::move(on_notice)](ThreadMessage& message,
                                                    const SystemControlContext& context) -> Roe<void> {
    auto parsed = Parse(message);
    if (!parsed) {
      return parsed.error();
    }
    if (!*parsed || !on_notice || context.sender_identity.empty()) {
      return {};
    }
    return on_notice(**parsed, context);
  };
  return family;
}

} // namespace device_features
} // namespace pp::delivery
