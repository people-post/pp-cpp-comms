#pragma once

#include <functional>
#include <mutex>
#include <optional>
#include "delivery/types/Names.h"

namespace pp::delivery {

/**
 * What the recipient's node relays answered to the copy one send left with them (RelaySendCoordinator, on its
 * background), for a send that has no other relay's answer to end with: whether one took it. The send makes it
 * (RelayEnvelope::node_relays), a new one for each attempt; one whose word is that a relay took it stays with the
 * message's later attempts, which leave no other copy with them. Thread-safe.
 */
class NodeRelayAnswer {
public:
  /** A copy is on its way to them. Called before the send returns, or never. */
  void Ask();
  /** One took it, or none will. The first word stands. */
  void End(bool taken);
  bool Asked() const;
  /** One of them has it. */
  bool Taken() const;
  /** `done` with that word, once: now when it is known, else on the thread that ends it. One caller. */
  void WhenEnded(std::function<void(bool taken)> done);

private:
  mutable std::mutex mutex_;
  bool asked_ = false;
  std::optional<bool> taken_;
  std::function<void(bool taken)> done_;
};

} // namespace pp::delivery
