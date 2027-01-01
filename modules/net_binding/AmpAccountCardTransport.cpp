#include "net_binding/AmpAccountCardTransport.h"

#include "net_binding/AmpLane.h"
#include "peer_rpc/PeerRpc.h"

#include "amp/L3/ChannelPolicy.h"

#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <utility>
#include <vector>
#include "net_binding/types/Names.h"

namespace pp::net_binding {
namespace {

/** A card is about 14 KB: one round trip on a live link (the reach comes first, within the same time). */
constexpr auto kFetchTimeout = std::chrono::milliseconds(6000);

std::vector<uint8_t> Body(const std::string& json) {
  return std::vector<uint8_t>(json.begin(), json.end());
}

} // namespace

struct AmpAccountCardTransport::Impl {
  WorkerPost post_worker;
  std::mutex answer_mutex;
  Answer answer;
  std::atomic<bool> stopped{true};
  std::unique_ptr<PeerRpcServer> server;

  /** A peer's request (on the worker): the card, or not_available. */
  void Serve(const std::vector<uint8_t>& body, const std::string& remote_peer_id,
             const std::shared_ptr<PeerRpcReply>& reply) {
    if (stopped.load(std::memory_order_acquire)) {
      return;
    }
    AccountCardReply out{.error = "not_available"};
    auto request = DecodeAccountCardRequest(std::string(body.begin(), body.end()));
    Answer answer_fn;
    {
      std::lock_guard lock(answer_mutex);
      answer_fn = answer;
    }
    if (request && answer_fn) {
      out = answer_fn(*request, remote_peer_id);
    }
    reply->Send(Body(EncodeAccountCardReply(out)));
  }
};

pp::amp::ChannelPolicy AmpAccountCardTransport::OpenPolicy() {
  // Card exchange shares by weight, after a call's audio and control (pp-specs traffic-classes TC001).
  pp::amp::ChannelPolicy policy = pp::amp::ControlJsonChannelPolicy();
  policy.traffic = AmpTrafficClassOf(kLane);
  return policy;
}

pp::amp::ChannelPolicy AmpAccountCardTransport::InboundPolicy() {
  return amp::InboundReplyPolicy(OpenPolicy());
}

AmpAccountCardTransport::AmpAccountCardTransport(std::shared_ptr<PeerPort> port, WorkerPost post_worker)
    : impl_(std::make_shared<Impl>()), port_(std::move(port)) {
  impl_->post_worker = std::move(post_worker);
  std::weak_ptr<Impl> weak = impl_;
  impl_->server = std::make_unique<PeerRpcServer>(
      PeerRpcServer::Options{.inbound_policy = InboundPolicy(),
                             .handler =
                                 [weak](std::vector<std::vector<uint8_t>> frames, const std::string& remote_peer_id,
                                        std::shared_ptr<PeerRpcReply> reply) {
                                   if (auto impl = weak.lock()) {
                                     impl->Serve(frames.front(), remote_peer_id, reply);
                                   }
                                 },
                             .post_worker = impl_->post_worker});
}

AmpAccountCardTransport::~AmpAccountCardTransport() {
  Stop();
}

AmpAccountCardTransport::Wire AmpAccountCardTransport::CopyWire() const {
  std::lock_guard lock(wire_mutex_);
  return Wire{.phase = phase_, .port = port_, .targets = targets_};
}

void AmpAccountCardTransport::Start() {
  std::shared_ptr<PeerPort> port;
  {
    std::lock_guard lock(wire_mutex_);
    if (phase_ != Phase::Built || !port_) {
      return;
    }
    phase_ = Phase::Started;
    port = port_;
  }
  impl_->stopped.store(false, std::memory_order_release);
  (void)impl_->server->Attach(std::move(port));
}

void AmpAccountCardTransport::Stop() {
  // Idempotent: the destructor Stops again, on whichever thread lets go last; there is nothing left to undo then.
  Wire wire;
  bool was_started = false;
  {
    std::lock_guard lock(wire_mutex_);
    if (phase_ == Phase::Stopped) {
      return;
    }
    was_started = phase_ == Phase::Started;
    phase_ = Phase::Stopped;
    wire.port = std::exchange(port_, nullptr);
    wire.targets = std::exchange(targets_, {});
  }
  impl_->stopped.store(true, std::memory_order_release);
  if (was_started) {
    impl_->server->Stop(); // the server lets go of its port too
  }
  {
    std::lock_guard lock(impl_->answer_mutex);
    impl_->answer = nullptr; // what it captured (the card service) is not called again
  }
  // The port and the targets' hooks go with `wire`, outside the lock.
}

void AmpAccountCardTransport::SetAnswer(Answer answer) {
  // The phase and the set under one lock: a Stop either sees this one set (and clears it) or comes first.
  std::lock_guard wire_lock(wire_mutex_);
  if (phase_ == Phase::Stopped) {
    return; // a shell serves nothing
  }
  std::lock_guard lock(impl_->answer_mutex);
  impl_->answer = std::move(answer);
}

void AmpAccountCardTransport::SetTargets(PeerTargets targets) {
  std::lock_guard lock(wire_mutex_);
  if (phase_ != Phase::Stopped) {
    targets_ = std::move(targets);
  }
}

void AmpAccountCardTransport::FetchAsync(const std::string& peer_id, const AccountCardRequest& request,
                                         std::function<void(Roe<AccountCardReply>)> on_done) {
  // A reply, a timeout or a failed open completes on the io lane: the caller's continuation goes to a worker, never
  // runs there. It verifies the card and writes the card store and contacts.json.
  auto finish = [on_done = std::move(on_done), post_worker = impl_->post_worker](Roe<AccountCardReply> value) {
    if (!on_done) {
      return;
    }
    auto deliver = [on_done, value = std::make_shared<Roe<AccountCardReply>>(std::move(value))]() mutable {
      on_done(std::move(*value));
    };
    post_worker ? post_worker(std::move(deliver)) : deliver();
  };
  const Wire wire = CopyWire();
  if (wire.phase == Phase::Stopped) {
    finish(Error("account card: detached")); // a shell answers at once, touching nothing
    return;
  }
  if (wire.phase != Phase::Started) {
    finish(Error("account card service not started"));
    return;
  }
  const std::optional<pp::amp::AmpGuest> guest = wire.port->Guest();
  if (!guest) {
    finish(Error("account card: no node"));
    return;
  }
  // Asked on the lane: a link that has just come up is seen there before it is published.
  guest->PostToIo(
      [weak = std::weak_ptr<Impl>(impl_), wire, peer_id, body = EncodeAccountCardRequest(request), finish]() {
        if (auto impl = weak.lock(); !impl || impl->stopped.load(std::memory_order_acquire)) {
          finish(Error("account card service stopped"));
          return;
        }
        if (!wire.targets.HasWay(wire.port->Guest(), peer_id, peer_id)) {
          finish(Error("account card: no link up and no address of its own")); // the caller reaches it, then asks again
          return;
        }
        wire.targets.BookAgain(peer_id);
        PeerRpcRequest ask{.peer_id = peer_id,
                           .reach = wire.targets.ReachOf(peer_id, peer_id),
                           .frames = {Body(body)},
                           .timeout = kFetchTimeout};
        AskPeer(wire.port, std::move(ask), [weak, finish](PeerRpcRoe answer) {
          auto impl = weak.lock();
          if (!impl || impl->stopped.load(std::memory_order_acquire)) {
            finish(Error("account card service stopped"));
            return;
          }
          if (!answer) {
            finish(Error("account card: " + answer.error().message));
            return;
          }
          finish(DecodeAccountCardReply(std::string(answer.value().begin(), answer.value().end())));
        });
      });
}

} // namespace pp::net_binding
