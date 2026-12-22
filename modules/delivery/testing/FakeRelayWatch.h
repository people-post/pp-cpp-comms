#pragma once

// A relay watch in memory, for records' tests (never linked into an app or a serving node).

#include "delivery/IRelayWatch.h"

#include <atomic>
#include <utility>
#include "delivery/types/Names.h"

namespace pp::delivery {

/** Held as soon as it starts (unless `SetReachable(false)`); the test says the relay's mail or refusal. */
class FakeRelayWatch final : public IRelayWatch {
public:
  explicit FakeRelayWatch(RelayWatchOptions options) : options_(std::move(options)) {}

  void SetReachable(bool reachable) { reachable_ = reachable; }
  /** The relay says mail is waiting: `on_mail`, inline. */
  void Mail() {
    if (watching_ && options_.on_mail) {
      options_.on_mail();
    }
  }
  /** The relay refuses the watch: `on_refused`, inline; no watch held. */
  void Refuse(const RelayAnswer& answer) {
    watching_ = false;
    if (options_.on_refused) {
      options_.on_refused(answer);
    }
  }
  const RelayWatchOptions& Options() const { return options_; }
  int Starts() const { return starts_; }

  void Start() override {
    ++starts_;
    watching_ = reachable_.load();
    if (watching_ && options_.on_mail) {
      options_.on_mail(); // an opening asks for a poll: mail may have come while none was held
    }
  }
  void Stop() override { watching_ = false; }
  bool Watching() const override { return watching_; }

private:
  RelayWatchOptions options_;
  std::atomic<bool> reachable_{true};
  std::atomic<bool> watching_{false};
  std::atomic<int> starts_{0};
};

} // namespace pp::delivery
