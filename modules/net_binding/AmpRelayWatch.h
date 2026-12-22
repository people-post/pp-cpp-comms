#pragma once

#include "core/net/RelayTransport.h"
#include "delivery/IRelayWatch.h"
#include "peer_rpc/PeerPort.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include "net_binding/types/Names.h"

namespace pp::net_binding {

/**
 * A held watch's channel: every frame read, none awaited (the pings and the silence check keep it honest), and its link
 * kept warm while it is open: a cold link silent for 5 s is evicted (pp-cpp-amp docs/KEEPALIVE.md), and a watch is
 * silent but for the relay's pings every 30 s.
 */
pp::amp::ChannelPolicy RelayWatchPolicy();

/**
 * A held `watch` on one relay over Amp, so a connected device need not poll (pp-specs contracts/relay/AMP.md § watch).
 * It opens a channel to the relay's PeerId on `/pp/rpc/relay/1.0.0` with no read timeout and sends `{op: "watch",
 * body}`, the body a fresh signed `poll_inbox` one; the relay keeps the channel and says `{op: "mail"}` when mail
 * arrives for the account, `{op: "ping"}` every 30 s otherwise.
 *
 * - `on_mail` runs on each mail and on each (re)opening, since mail may have come while it was closed: the owner polls.
 * - A refused watch is answered like any call (an answer frame) and closed: `on_refused` hears the answer
 *   (`not_registered`: register again) and the watch waits out its back-off, the longest for a 4xx.
 * - After a close, a failure or `silence_ms` (90 s) without a frame it opens again, signed again: first after
 *   `first_retry_ms` (2 s), doubling to `max_retry_ms` (5 min); any frame heard resets the back-off.
 *
 * The relay is reached as AmpRelayTransport reaches it (the mesh's full reach, RelayDialHints), on a port of its own
 * with RelayWatchPolicy. Threads: Start and Stop from any thread; signing and the callbacks run on `post_worker`'s
 * thread (none: inline); the opens are asynchronous and nothing parks. Callbacks that come after Stop or a later
 * opening are ignored; the watch may be destroyed at any time after Stop.
 */
class AmpRelayWatch : public IRelayWatch {
public:
  using WorkerPost = RelayWatchOptions::WorkerPost;
  using IoAfter = RelayWatchOptions::IoAfter;

  /** Records' options (no `post_after`: the port's node's timers, AmpRuntime::PostAfter), and the port. */
  struct Options : RelayWatchOptions {
    /** The relay protocol's port with RelayWatchPolicy (the timers are its node's lane). */
    std::shared_ptr<PeerPort> port;
  };

  explicit AmpRelayWatch(Options options);
  /** On `port` (the relay protocol's, RelayWatchPolicy). */
  AmpRelayWatch(std::shared_ptr<PeerPort> port, RelayWatchOptions options);
  ~AmpRelayWatch() override;
  AmpRelayWatch(const AmpRelayWatch&) = delete;
  AmpRelayWatch& operator=(const AmpRelayWatch&) = delete;

  void Start() override;
  void Stop() override;
  bool Watching() const override;

private:
  struct State;
  std::shared_ptr<State> state_;
};

} // namespace pp::net_binding
