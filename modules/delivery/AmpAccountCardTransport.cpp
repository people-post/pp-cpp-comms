#include "delivery/AmpAccountCardTransport.h"

#include "mesh/l4/shared/InboundReply.h"
#include "mesh/shared/AmpUntilSettled.h"

#include "amp/L3/ChannelPolicy.h"
#include "amp/L3/ChannelSession.h"

#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <vector>
#include "delivery/types/Names.h"

namespace pp::delivery {
namespace {

using Clock = std::chrono::steady_clock;
/** A card is about 14 KB: one round trip on a live link (the reach comes first, within the same time). */
constexpr auto kFetchTimeout = std::chrono::milliseconds(6000);

std::vector<uint8_t> Body(const std::string& json) {
  return std::vector<uint8_t>(json.begin(), json.end());
}

} // namespace

struct AmpAccountCardTransport::Impl : std::enable_shared_from_this<Impl> {
  WorkerPost post_worker;
  std::shared_ptr<PeerPort> port;
  std::mutex answer_mutex;
  Answer answer;
  std::atomic<bool> stopped{true};

  /** A peer's request channel: kept open for the worker's reply (InboundReply.h). On the io lane. */
  void HandleInbound(pp::amp::PortChannel channel) {
    if (stopped.load(std::memory_order_acquire) || channel.peer_id.empty() || !channel.session) {
      if (channel.session) {
        channel.session->Reset();
      }
      return;
    }
    (void)channel.session->SetPolicy(InboundPolicy());
    // The handler holds its session (nothing else does): a closed session drops its handlers, and the session with them.
    std::shared_ptr<pp::amp::ChannelSession> own = channel.session;
    std::weak_ptr<Impl> weak = weak_from_this();
    channel.session->SetFrameHandler(
        [weak, own, remote_peer_id = channel.peer_id,
         post_io = PostToIoOf(port ? port->Guest() : std::nullopt)](Roe<std::vector<uint8_t>> frame) {
          auto self = weak.lock();
          const std::shared_ptr<pp::amp::ChannelSession>& session = own;
          if (!self || !session || !frame || self->stopped.load(std::memory_order_acquire)) {
            return false;
          }
          auto body = std::move(*frame);
          auto reply = mesh::MakeInboundReply(session, post_io);
          auto task = [weak, reply, remote_peer_id, body = std::move(body)]() {
            auto impl = weak.lock();
            if (!impl || impl->stopped.load(std::memory_order_acquire)) {
              return;
            }
            AccountCardReply out{.error = "not_available"};
            auto request = DecodeAccountCardRequest(std::string(body.begin(), body.end()));
            Answer answer_fn;
            {
              std::lock_guard lock(impl->answer_mutex);
              answer_fn = impl->answer;
            }
            if (request && answer_fn) {
              out = answer_fn(*request, remote_peer_id);
            }
            reply->Send(Body(EncodeAccountCardReply(out)));
            reply->Close();
          };
          self->post_worker ? self->post_worker(std::move(task)) : task();
          return true;
        });
  }
};

pp::amp::ChannelPolicy AmpAccountCardTransport::OpenPolicy() {
  return pp::amp::ControlJsonChannelPolicy();
}

pp::amp::ChannelPolicy AmpAccountCardTransport::InboundPolicy() {
  return mesh::InboundReplyPolicy(pp::amp::ControlJsonChannelPolicy());
}

AmpAccountCardTransport::AmpAccountCardTransport(std::shared_ptr<PeerPort> port, WorkerPost post_worker)
    : impl_(std::make_shared<Impl>()), port_(std::move(port)) {
  impl_->post_worker = std::move(post_worker);
  impl_->port = port_;
}

AmpAccountCardTransport::~AmpAccountCardTransport() {
  Stop();
}

void AmpAccountCardTransport::Start() {
  if (started_ || !port_) {
    return;
  }
  started_ = true;
  impl_->stopped.store(false, std::memory_order_release);
  std::weak_ptr<Impl> weak = impl_;
  (void)port_->Serve([weak](pp::amp::PortChannel channel) {
    if (auto impl = weak.lock()) {
      impl->HandleInbound(std::move(channel));
    } else if (channel.session) {
      channel.session->Reset();
    }
  });
}

void AmpAccountCardTransport::Stop() {
  if (!started_) {
    return;
  }
  started_ = false;
  impl_->stopped.store(true, std::memory_order_release);
  port_->StopServing();
}

void AmpAccountCardTransport::SetAnswer(Answer answer) {
  std::lock_guard lock(impl_->answer_mutex);
  impl_->answer = std::move(answer);
}

void AmpAccountCardTransport::SetTargets(PeerTargets targets) {
  targets_ = std::move(targets);
}

void AmpAccountCardTransport::FetchAsync(const std::string& peer_id, const AccountCardRequest& request,
                                         std::function<void(Roe<AccountCardReply>)> on_done) {
  auto settled = std::make_shared<std::atomic<bool>>(false);
  auto session_holder = std::make_shared<std::shared_ptr<pp::amp::ChannelSession>>();
  // A reply, a timeout or a failed open completes on the io lane: the caller's continuation goes to a worker, never runs
  // there. It verifies the card and writes the card store and contacts.json (#816).
  auto finish = std::make_shared<std::function<void(Roe<AccountCardReply>)>>(
      [on_done = std::move(on_done), settled, session_holder,
       post_worker = impl_->post_worker](Roe<AccountCardReply> value) {
        if (settled->exchange(true, std::memory_order_acq_rel)) {
          return;
        }
        if (*session_holder) {
          (*session_holder)->Close();
        }
        if (on_done) {
          auto deliver = [on_done, value = std::make_shared<Roe<AccountCardReply>>(std::move(value))]() mutable {
            on_done(std::move(*value));
          };
          post_worker ? post_worker(std::move(deliver)) : deliver();
        }
      });
  if (!started_) {
    (*finish)(Error("account card service not started"));
    return;
  }
  const auto deadline = Clock::now() + kFetchTimeout;
  pp::amp::PortHandlers handlers;
  handlers.on_frame = [finish](Roe<std::vector<uint8_t>> frame) {
    if (!frame) {
      (*finish)(Error("account card: no reply"));
      return false;
    }
    (*finish)(DecodeAccountCardReply(std::string(frame->begin(), frame->end())));
    return false;
  };
  std::weak_ptr<Impl> weak = impl_;
  port_->Open(peer_id, targets_.ReachOf(peer_id, peer_id), kFetchTimeout, std::move(handlers),
              [weak, port = port_, json = EncodeAccountCardRequest(request), finish, settled, session_holder,
               deadline](mesh::MeshPortOpenRoe opened) {
                if (opened) {
                  *session_holder = opened.value().channel.session;
                }
                auto impl = weak.lock();
                if (!impl || impl->stopped.load(std::memory_order_acquire)) {
                  (*finish)(Error("account card service stopped"));
                  return;
                }
                if (!opened) {
                  (*finish)(Error("account card: " + opened.error().message));
                  return;
                }
                if (!*session_holder || !(*session_holder)->Send(Body(json))) {
                  (*finish)(Error("account card: request not sent"));
                  return;
                }
                mesh::AmpScheduleUntilSettled(
                    PostToIoOf(port->Guest()), settled, deadline,
                    [finish]() { (*finish)(Error("account card: timed out")); }, PostAfterOf(port->Guest()));
              });
}

} // namespace pp::delivery
