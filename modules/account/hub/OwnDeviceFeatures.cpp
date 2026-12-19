#include "account/hub/OwnDeviceFeatures.h"

#include "core/people/DeviceFeatures.h"

#include "common/Logger.h"

#include <algorithm>
#include <utility>
#include "account/types/Names.h"

namespace pp::account {

namespace {

logging::Logger Log() {
  return logging::getLogger("OwnAccount");
}

bool Lists(const AccountCard& card, const std::string& peer_id) {
  return std::any_of(card.devices.begin(), card.devices.end(),
                     [&peer_id](const AccountCardDevice& device) { return device.peer_id == peer_id; });
}

} // namespace

uint32_t OwnDeviceFeatures::StatedOn(const AccountCard& card, const std::string& peer_id) {
  const auto each = DeviceFeaturesOf(card);
  if (!each) {
    return 0;
  }
  for (size_t i = 0; i < card.devices.size(); ++i) {
    if (card.devices[i].peer_id == peer_id) {
      return (*each)[i];
    }
  }
  return 0;
}

void OwnDeviceFeatures::SetPorts(Ports ports) {
  std::lock_guard lock(mutex_);
  ports_ = std::move(ports);
}

void OwnDeviceFeatures::Set(const uint32_t features) {
  Ports ports;
  {
    std::lock_guard lock(mutex_);
    features_ = features;
    ports = ports_;
  }
  const std::string self = ports.self ? ports.self() : std::string();
  if (!self.empty() && ports.tell_card) {
    (void)ports.tell_card(self, features);
  }
}

void OwnDeviceFeatures::Check(const AccountCard& newest) {
  Ports ports;
  uint32_t features = 0;
  {
    std::lock_guard lock(mutex_);
    if (!features_ || newest.issued_at == acted_on_) {
      return;
    }
    ports = ports_;
    features = *features_;
  }
  const std::string self = ports.self ? ports.self() : std::string();
  if (self.empty() || !Lists(newest, self) || StatedOn(newest, self) == features) {
    return; // not on the list (yet): a device joining speaks once the card lists it
  }
  {
    std::lock_guard lock(mutex_);
    if (newest.issued_at == acted_on_) {
      return;
    }
    acted_on_ = newest.issued_at;
  }
  if (ports.tell_card) {
    (void)ports.tell_card(self, features); // told again: a card taken since may have dropped what was told
  }
  if (newest.devices.front().peer_id == self) {
    if (ports.reissue) {
      ports.reissue(); // the main device: its next card carries our bits
    }
    return;
  }
  auto notice = device_features::Build(self, features);
  auto sent = notice ? (ports.notify_own_devices ? ports.notify_own_devices(*notice) : Roe<void>(Error("no lane")))
                     : Roe<void>(notice.error());
  if (!sent) {
    Log().info << "device features not told to our other devices: " << sent.error().message;
    std::lock_guard lock(mutex_);
    acted_on_ = 0; // the next check tries again
  }
}

Roe<void> OwnDeviceFeatures::OnNotice(const device_features::Notice& notice, const SystemControlContext& context) {
  Ports ports;
  {
    std::lock_guard lock(mutex_);
    ports = ports_;
  }
  const std::string account_id = ports.account_id ? ports.account_id() : std::string();
  if (account_id.empty() || context.sender_identity != account_id) {
    return {}; // only our own devices speak for our devices
  }
  if (context.sender_device != notice.device) {
    return Error("device features notice: about another device than its sender");
  }
  const std::string self = ports.self ? ports.self() : std::string();
  const auto newest = ports.newest_card ? ports.newest_card() : std::nullopt;
  if (!newest || newest->devices.empty() || notice.device == self || !Lists(*newest, notice.device)) {
    return {}; // a device our newest card does not list: it speaks again once one does
  }
  const bool told = ports.tell_card && ports.tell_card(notice.device, notice.features);
  if (newest->devices.front().peer_id == self && (told || StatedOn(*newest, notice.device) != notice.features) &&
      ports.reissue) {
    ports.reissue();
  }
  return {};
}

} // namespace pp::account
