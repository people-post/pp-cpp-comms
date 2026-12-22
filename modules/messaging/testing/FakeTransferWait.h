#pragma once

// Whether automatic downloads wait, as a bool the test sets (never linked into an app or a serving node).

#include "messaging/TransferWait.h"

#include <atomic>

namespace pp::messaging {

class FakeTransferWait final : public TransferWait {
public:
  std::atomic<bool> wait{false};
  bool AutomaticDownloadsWait() const override { return wait.load(); }
};

} // namespace pp::messaging
