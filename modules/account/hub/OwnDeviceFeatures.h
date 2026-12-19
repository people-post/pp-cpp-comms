#pragma once

#include "core/people/AccountCard.h"
#include "delivery/DeviceFeaturesNotice.h"
#include "delivery/types/MessageRecordTypes.h"
#include "delivery/types/SystemControl.h"

#include "common/Error.h"

#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include "account/types/Names.h"

namespace pp::account {

/**
 * What each of our devices can do, on our account card's `device_features` entry (core/people/DeviceFeatures.h;
 * projects/file-delivery DESIGN.md § The device_features entry). This device's bits are told to our card at start
 * (Set). Whenever our newest card states them wrongly (Check), the main device issues the card again with them, and
 * any other device tells the account's devices with a `device_features` notice; the main device writes what a notice
 * tells (OnNotice) and issues the card again. A device of ours only speaks for itself: a notice from another account,
 * or about another device than its sender, changes nothing. Any thread.
 */
class OwnDeviceFeatures {
public:
  struct Ports {
    /** This device's PeerId; empty before our card is at hand. */
    std::function<std::string()> self;
    /** Our Account ID; empty before the identity reads. */
    std::function<std::string()> account_id;
    /** Our newest card as kept; none before one. */
    std::function<std::optional<AccountCard>()> newest_card;
    /** Tells our card a device's bits (OwnCards::SetDeviceFeatures): true when that changed what was told. */
    std::function<bool(const std::string& peer_id, uint32_t features)> tell_card;
    /** The main device issues our card again and announces it (off the caller's thread). */
    std::function<void()> reissue;
    /** A notice to our account's other devices (the control lane). */
    std::function<Roe<void>(const ThreadMessage& notice)> notify_own_devices;
  };

  /** The bits `peer_id` has on `card`: 0 when it is not listed, or the card has no entry that reads. */
  static uint32_t StatedOn(const AccountCard& card, const std::string& peer_id);

  void SetPorts(Ports ports);
  /** This device's bits, before our first card is asked for: the cards it issues carry them. */
  void Set(uint32_t features);
  /** Our newest card (it changed, or at start): when it states this device's bits wrongly, they are put right. */
  void Check(const AccountCard& newest);
  /** A `device_features` notice off the control lane (device_features::MakeFamily's). */
  Roe<void> OnNotice(const device_features::Notice& notice, const SystemControlContext& context);

private:
  std::mutex mutex_;
  Ports ports_;
  std::optional<uint32_t> features_;
  /** The `issued_at` of the newest card this device already acted on (each card once). */
  int64_t acted_on_ = 0;
};

} // namespace pp::account
