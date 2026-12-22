#include "peer_rpc/PeerRpc.h"

#include "amp/L3/ChannelSession.h"
#include "amp/link/AmpGuest.h"

#include <atomic>
#include <future>
#include <utility>
#include "peer_rpc/types/Names.h"

namespace pp::peer_rpc {

namespace {

using Clock = std::chrono::steady_clock;

/** The lane's post through `port`: nothing once the port is gone or detached (no guest). */
std::function<void(std::function<void()>)> PostThrough(std::weak_ptr<PeerPort> port) {
  return [port = std::move(port)](std::function<void()> task) {
    if (auto live = port.lock()) {
      if (std::optional<pp::amp::AmpGuest> guest = live->Guest()) {
        guest->PostToIo(std::move(task));
      }
    }
  };
}

/** One request in flight: settles once, whichever comes first (the answer, a failure, the deadline). */
struct Ask {
  std::weak_ptr<PeerPort> port;
  std::function<void(PeerRpcRoe)> done;
  std::mutex mu;
  bool settled = false;                             // mu
  std::shared_ptr<pp::amp::ChannelSession> session; // mu: the session's handlers hold this Ask until it settles

  /** Settle with `value`; the channel closes here on the lane, or is posted there from another thread. */
  void Finish(PeerRpcRoe value, const bool on_lane) {
    std::shared_ptr<pp::amp::ChannelSession> open;
    {
      std::lock_guard lock(mu);
      if (settled) {
        return;
      }
      settled = true;
      open = std::exchange(session, nullptr);
    }
    if (open) {
      if (on_lane) {
        if (!open->IsClosed()) {
          open->Close();
        }
      } else {
        PostThrough(port)([open]() {
          if (!open->IsClosed()) {
            open->Close();
          }
        });
      }
    }
    if (auto answer = std::exchange(done, nullptr)) {
      answer(std::move(value));
    }
  }

  /** Keep the open channel until the answer; false when the request settled first (the caller closes it). */
  bool Hold(std::shared_ptr<pp::amp::ChannelSession> opened) {
    std::lock_guard lock(mu);
    if (settled) {
      return false;
    }
    session = std::move(opened);
    return true;
  }
};

std::shared_ptr<Ask> StartAsk(const std::shared_ptr<PeerPort>& port, PeerRpcRequest request,
                              std::function<void(PeerRpcRoe)> done) {
  auto ask = std::make_shared<Ask>();
  ask->port = port;
  ask->done = std::move(done);
  if (!port) {
    ask->Finish(PeerRpcFailure::Of(PeerRpcErr::NotOpened, "no port to open on"), true);
    return ask;
  }
  if (request.peer_id.empty()) {
    ask->Finish(PeerRpcFailure::Of(PeerRpcErr::NotOpened, "no PeerId to open to"), true);
    return ask;
  }
  const auto deadline = Clock::now() + request.timeout;
  pp::amp::PortHandlers handlers;
  handlers.on_frame = [ask](Roe<std::vector<uint8_t>> frame) {
    if (!frame) {
      ask->Finish(PeerRpcFailure::Of(PeerRpcErr::NoAnswer,
                                     pp::detail::AppendFrom("the answer was not read", "read", frame.error().message)),
                  true);
    } else {
      ask->Finish(std::move(frame.value()), true);
    }
    return false;
  };
  handlers.on_closed = [ask](const pp::amp::ChannelEnd& end) {
    ask->Finish(PeerRpcFailure::Of(PeerRpcErr::NoAnswer,
                                   pp::detail::AppendFrom("the channel ended before an answer", "end", end.text)),
                true);
  };
  port->Open(
      request.peer_id, request.reach, request.timeout, std::move(handlers),
      [ask, frames = std::move(request.frames), deadline](mesh::MeshPortOpenRoe opened) mutable {
        if (!opened) {
          ask->Finish(PeerRpcFailure::Of(PeerRpcErr::NotOpened,
                                         pp::detail::AppendFrom("the open failed", "open", opened.error().message),
                                         opened.error()),
                      true);
          return;
        }
        std::shared_ptr<pp::amp::ChannelSession> session = opened.value().channel.session;
        if (!session) {
          ask->Finish(PeerRpcFailure::Of(PeerRpcErr::NotOpened, "the port answered no channel"), true);
          return;
        }
        if (!ask->Hold(session)) {
          session->Close(); // settled while it opened (the waiter's deadline)
          return;
        }
        for (std::vector<uint8_t>& frame : frames) {
          if (auto sent = session->Send(std::move(frame)); !sent) {
            ask->Finish(PeerRpcFailure::Of(PeerRpcErr::NotSent, pp::detail::AppendFrom("a request frame did not go out",
                                                                                       "send", sent.error().message)),
                        true);
            return;
          }
        }
        // The answer's deadline, on Amp's clock (a channel's read timeout is its own backstop).
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
        auto port = ask->port.lock();
        std::optional<pp::amp::AmpGuest> guest = port ? port->Guest() : std::nullopt;
        if (remaining.count() <= 0) {
          ask->Finish(PeerRpcFailure::Of(PeerRpcErr::TimedOut, "no answer in time"), true);
        } else if (guest) {
          guest->PostAfter(
              remaining, [ask]() { ask->Finish(PeerRpcFailure::Of(PeerRpcErr::TimedOut, "no answer in time"), true); });
        }
      });
  return ask;
}

} // namespace

PeerRpcFailure PeerRpcFailure::Of(const PeerRpcErr e, std::string detail,
                                  std::optional<pp::amp::PortOpenFailure> open) {
  PeerRpcFailure failure;
  failure.code = static_cast<int32_t>(e);
  failure.category = 0;
  failure.message = std::move(detail);
  failure.open = std::move(open);
  return failure;
}

void AskPeer(const std::shared_ptr<PeerPort>& port, PeerRpcRequest request, std::function<void(PeerRpcRoe)> done) {
  (void)StartAsk(port, std::move(request), std::move(done));
}

PeerRpcRoe AskPeerAndWait(const std::shared_ptr<PeerPort>& port, PeerRpcRequest request) {
  auto promise = std::make_shared<std::promise<PeerRpcRoe>>();
  std::future<PeerRpcRoe> answer = promise->get_future();
  const auto deadline = Clock::now() + request.timeout;
  auto ask = StartAsk(port, std::move(request), [promise](PeerRpcRoe value) { promise->set_value(std::move(value)); });
  if (answer.wait_until(deadline) != std::future_status::ready) {
    ask->Finish(PeerRpcFailure::Of(PeerRpcErr::TimedOut, "no answer in time"), false);
  }
  return answer.get();
}

struct PeerRpcServer::State : std::enable_shared_from_this<State> {
  Options options;
  std::atomic<bool> stopped{true};

  /** A peer's request channel (on the io lane): its frames, then the worker's answer (InboundReply.h). */
  void HandleInbound(pp::amp::PortChannel channel, std::function<void(std::function<void()>)> post_io) {
    if (stopped.load(std::memory_order_acquire) || channel.peer_id.empty() || !channel.session) {
      if (channel.session) {
        channel.session->Reset();
      }
      return;
    }
    // The port binds what its own opens want (read_once); a request stays open for its reply.
    (void)channel.session->SetPolicy(options.inbound_policy);
    // The handler holds its session (nothing else does): a closed session drops its handlers, and the session with them.
    std::shared_ptr<pp::amp::ChannelSession> own = channel.session;
    auto frames = std::make_shared<std::vector<std::vector<uint8_t>>>();
    auto expected = std::make_shared<size_t>(0);
    std::weak_ptr<State> weak = weak_from_this();
    channel.session->SetFrameHandler([weak, own, frames, expected, remote_peer_id = channel.peer_id,
                                      post_io = std::move(post_io)](Roe<std::vector<uint8_t>> frame) {
      auto self = weak.lock();
      if (!self || !own || !frame || self->stopped.load(std::memory_order_acquire)) {
        return false;
      }
      if (frames->empty()) {
        *expected = self->options.frame_count ? self->options.frame_count(frame.value()) : 1;
        if (*expected == 0) {
          return false; // malformed: the channel closes
        }
      }
      frames->push_back(std::move(frame.value()));
      if (frames->size() < *expected) {
        return true;
      }
      // `reply` closes the channel once its last owner (the worker's task) lets go.
      auto task = [weak, reply = amp::MakeInboundReply(own, post_io), remote_peer_id,
                   request = std::exchange(*frames, {})]() mutable {
        auto state = weak.lock();
        if (!state || state->stopped.load(std::memory_order_acquire) || !state->options.handler) {
          return;
        }
        state->options.handler(std::move(request), remote_peer_id, std::move(reply));
      };
      if (self->options.post_worker) {
        self->options.post_worker(std::move(task));
      } else {
        task();
      }
      return true;
    });
  }
};

PeerRpcServer::PeerRpcServer(Options options) : state_(std::make_shared<State>()) {
  state_->options = std::move(options);
}

PeerRpcServer::~PeerRpcServer() {
  Stop();
}

bool PeerRpcServer::Attach(std::shared_ptr<PeerPort> port) {
  std::shared_ptr<PeerPort> old;
  {
    std::lock_guard lock(mu_);
    old = std::exchange(port_, port);
  }
  if (old && old != port) {
    old->StopServing();
  }
  if (!port) {
    state_->stopped.store(true, std::memory_order_release);
    return false;
  }
  state_->stopped.store(false, std::memory_order_release);
  std::weak_ptr<State> weak = state_;
  std::weak_ptr<PeerPort> weak_port = port;
  return port->Serve([weak, weak_port](pp::amp::PortChannel channel) {
    auto state = weak.lock();
    if (!state || weak_port.expired()) {
      if (channel.session) {
        channel.session->Reset();
      }
      return;
    }
    state->HandleInbound(std::move(channel), PostThrough(weak_port));
  });
}

void PeerRpcServer::Stop() {
  state_->stopped.store(true, std::memory_order_release);
  std::shared_ptr<PeerPort> port;
  {
    std::lock_guard lock(mu_);
    port = std::exchange(port_, nullptr);
  }
  if (port) {
    port->StopServing();
  }
}

} // namespace pp::peer_rpc
