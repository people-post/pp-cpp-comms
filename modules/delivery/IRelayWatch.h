#pragma once

#include "core/net/RelayTransport.h"
#include "delivery/types/Lane.h"

#include "common/Error.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>
#include "delivery/types/Names.h"

namespace pp::delivery {

/** What a relay watch needs from records: which relay, how to sign the ask, and whom to tell. */
struct RelayWatchOptions {
  using WorkerPost = std::function<void(std::function<void()>)>;
  using IoAfter = std::function<void(std::chrono::milliseconds, std::function<void()>)>;

  std::string relay_peer_id;
  std::vector<std::string> hints;
  /** A fresh signed `poll_inbox` body (RelayMailboxClient::SignedPollInboxBody), on the worker. */
  std::function<Roe<Object>()> signed_body;
  /** Mail may be waiting: poll the relay. On the worker. */
  std::function<void()> on_mail;
  /** The relay refused the watch with this answer. On the worker. */
  std::function<void(const RelayAnswer& answer)> on_refused;
  WorkerPost post_worker;
  /** Timers: the back-off and the silence check. None: the binding's own. */
  IoAfter post_after;
  /** Monotonic ms: when a frame was last heard. None: the steady clock. */
  std::function<int64_t()> now_ms;
  int64_t silence_ms = 90'000;
  int64_t first_retry_ms = 2'000;
  int64_t max_retry_ms = 300'000;
};

/**
 * Hear that a relay holds mail for us while we watch it, in records' words (pp-specs contracts/relay/AMP.md § watch):
 * `on_mail` on each mail and on each (re)opening; a refusal to `on_refused`; it opens again by itself after a close, a
 * failure or a silence. The network binding implements it.
 */
class IRelayWatch {
public:
  /** A relay node's own service. */
  static constexpr Lane kLane = Lane::RelayService;

  virtual ~IRelayWatch() = default;
  virtual void Start() = 0;
  virtual void Stop() = 0;
  /** A watch is held now: its channel open and the watch sent. */
  virtual bool Watching() const = 0;
};

} // namespace pp::delivery
