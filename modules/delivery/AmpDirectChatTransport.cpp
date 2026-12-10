#include "delivery/AmpDirectChatTransport.h"

#include "mesh/l4/shared/InboundReply.h"

#include "delivery/types/MessagingJson.h"
#include "delivery/types/MessagingLimits.h"
#include "amp/L3/ChannelPolicy.h"
#include "amp/L3/ChannelSession.h"
#include "mesh/shared/AmpUntilSettled.h"

#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <vector>
#include "common/Logger.h"
#include "common/ValueJson.h"
#include "delivery/types/Names.h"

namespace pp::delivery {

namespace {

using Clock = std::chrono::steady_clock;

/** The whole send: the open (its reach included) and the peer's ack. */
constexpr auto kSendTimeout = std::chrono::milliseconds(4000);

std::vector<uint8_t> JsonToBody(const std::string& json_utf8) {
  return std::vector<uint8_t>(json_utf8.begin(), json_utf8.end());
}

std::chrono::milliseconds Remaining(const Clock::time_point deadline) {
  const auto now = Clock::now();
  return now >= deadline ? std::chrono::milliseconds(1)
                         : std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
}

void RunWorker(const AmpDirectChatTransport::WorkerPost& post_worker, std::function<void()> task) {
  if (post_worker) {
    post_worker(std::move(task));
  } else {
    task();
  }
}

} // namespace

struct AmpDirectChatTransport::Impl : std::enable_shared_from_this<Impl> {
  WorkerPost post_worker;
  std::shared_ptr<PeerPort> port;
  std::mutex handler_mutex;
  InboundHandler inbound;
  std::atomic<bool> stopped{true};

  /** A peer's channel, bound with the chat policy: kept open for the worker's ack (InboundReply.h). On the io lane. */
  void HandleInbound(pp::amp::PortChannel channel) {
    if (stopped.load(std::memory_order_acquire) || channel.peer_id.empty() || !channel.session) {
      if (channel.session) {
        channel.session->Reset();
      }
      return;
    }
    // The port binds read_once (what a send's own channel wants); an inbound request stays open for its reply.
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
          // Keep the channel open for the worker's ack (InboundReply.h); `reply` closes it.
          auto reply = mesh::MakeInboundReply(session, post_io);
          RunWorker(self->post_worker, [weak, reply, remote_peer_id, body = std::move(body)]() mutable {
            auto impl = weak.lock();
            if (!impl || impl->stopped.load(std::memory_order_acquire)) {
              return;
            }
            const std::string json_utf8(body.begin(), body.end());
            auto root = TryParseObject(json_utf8);
            if (!root) {
              return;
            }
            auto envelope = ParseRelayEnvelope(*root);
            if (!envelope) {
              return;
            }
            InboundHandler handler;
            {
              std::lock_guard lock(impl->handler_mutex);
              handler = impl->inbound;
            }
            static const std::string kAck = R"({"ok":true})";
            reply->Send(JsonToBody(kAck));
            reply->Close();
            if (handler) {
              handler(std::move(*envelope), remote_peer_id);
            }
          });
          return true;
        });
  }
};

pp::amp::ChannelPolicy AmpDirectChatTransport::OpenPolicy() {
  return pp::amp::ControlJsonChannelPolicy();
}

pp::amp::ChannelPolicy AmpDirectChatTransport::InboundPolicy() {
  return mesh::InboundReplyPolicy(pp::amp::ControlJsonChannelPolicy());
}

AmpDirectChatTransport::AmpDirectChatTransport(std::shared_ptr<PeerPort> port, WorkerPost post_worker)
    : impl_(std::make_shared<Impl>()), port_(std::move(port)), post_worker_(std::move(post_worker)) {
  impl_->post_worker = post_worker_;
  impl_->port = port_;
}

AmpDirectChatTransport::~AmpDirectChatTransport() {
  Stop();
}

void AmpDirectChatTransport::Start() {
  if (started_ || !port_) {
    return;
  }
  started_ = true;
  impl_->stopped.store(false, std::memory_order_release);
  std::weak_ptr<Impl> weak = impl_;
  if (!port_->Serve([weak](pp::amp::PortChannel channel) {
        if (auto impl = weak.lock()) {
          impl->HandleInbound(std::move(channel));
        } else if (channel.session) {
          channel.session->Reset();
        }
      })) {
    // Sends still go: another server of the protocol on this node answers its peers (a probe's own).
    logging::getLogger("AmpDirectChatTransport").warning << "chat is served by another port on this node";
  }
}

void AmpDirectChatTransport::Stop() {
  // Idempotent: the destructor Stops again, after the mesh went (the port is detached then: nothing to undo).
  if (!started_) {
    return;
  }
  started_ = false;
  impl_->stopped.store(true, std::memory_order_release);
  port_->StopServing();
  std::lock_guard lock(impl_->handler_mutex);
  impl_->inbound = nullptr;
}

void AmpDirectChatTransport::SetInboundHandler(InboundHandler handler) {
  std::lock_guard lock(impl_->handler_mutex);
  impl_->inbound = std::move(handler);
}

void AmpDirectChatTransport::SetTargets(PeerTargets targets) {
  targets_ = std::move(targets);
}

DirectSendFailure AmpDirectChatTransport::WrapOpenFailure(const pp::amp::PortOpenFailure& open) {
  using pp::amp::PortOpenErr;
  // The mesh's reach names its own failure in the message ("… [DialInBackoff]"): the finer code where it says one.
  const auto says = [&open](const char* name) { return open.message.find(name) != std::string::npos; };
  DirectSendErr code = DirectSendErr::Generic;
  switch (open.GetCode()) {
    case PortOpenErr::NoAddress:
      code = DirectSendErr::NoAddress;
      break;
    case PortOpenErr::Busy:
      code = says("[DialInBackoff]") ? DirectSendErr::DialInBackoff : DirectSendErr::DialBusy;
      break;
    case PortOpenErr::Unreachable:
    case PortOpenErr::Timeout:
      code = says("[TransportFailed]") ? DirectSendErr::TransportFailed : DirectSendErr::NoAnswer;
      break;
    case PortOpenErr::HandshakeFailed:
      code = DirectSendErr::Refused;
      break;
    case PortOpenErr::Refused:
    case PortOpenErr::RefusedNoHandler:
    case PortOpenErr::LinkGone:
      code = DirectSendErr::ChannelFailed;
      break;
    case PortOpenErr::VersionMismatch:
      code = DirectSendErr::VersionMismatch;
      break;
    case PortOpenErr::Ok:
      code = DirectSendErr::Generic;
      break;
  }
  return DirectSendFailure::Of(code, ::pp::detail::AppendFrom("amp direct chat: open failed", "open", open.message));
}

std::string AmpDirectChatTransport::ReachableKey(const std::string& key) const {
  // The guest's reads: what the io lane published while the host publishes link state, so the send path never waits
  // for its turn (#816).
  return port_ ? targets_.Pick(port_->Guest(), key) : std::string();
}

bool AmpDirectChatTransport::IsPeerConnected(const std::string& peer_key) const {
  const std::optional<pp::amp::AmpGuest> guest = port_ ? port_->Guest() : std::nullopt;
  if (!guest || peer_key.empty()) {
    return false;
  }
  for (const std::string& peer_id : targets_.PeerIdsOf(peer_key)) {
    if (guest->IsConnected(peer_id)) {
      return true;
    }
  }
  return false;
}

bool AmpDirectChatTransport::IsPeerReachable(const std::string& peer_identity_value) const {
  return !ReachableKey(peer_identity_value).empty();
}

void AmpDirectChatTransport::SendEnvelopeAsync(const std::string& peer_account_id, const RelayEnvelope& envelope,
                                               std::function<void(DirectSendRoe)> on_done) {
  auto settled = std::make_shared<std::atomic<bool>>(false);
  auto session_holder = std::make_shared<std::shared_ptr<pp::amp::ChannelSession>>();
  // Once, whichever comes first: the ack, a failure or the deadline; the channel closes with it.
  auto finish = std::make_shared<std::function<void(DirectSendRoe)>>(
      [on_done = std::move(on_done), settled, session_holder](DirectSendRoe value) {
        if (settled->exchange(true, std::memory_order_acq_rel)) {
          return;
        }
        if (*session_holder) {
          (*session_holder)->Close();
        }
        if (on_done) {
          on_done(std::move(value));
        }
      });

  if (!started_) {
    (*finish)(DirectSendFailure::Of(DirectSendErr::NotStarted, "amp direct chat service not started"));
    return;
  }
  const std::string peer_id = ReachableKey(peer_account_id);
  if (peer_id.empty()) {
    (*finish)(DirectSendFailure::Of(DirectSendErr::NoAddress, "Peer-direct endpoint not registered"));
    return;
  }

  const std::string envelope_json = DumpJson(RelayEnvelopeToJson(envelope));
  const auto deadline = Clock::now() + kSendTimeout;
  std::weak_ptr<Impl> weak = impl_;
  pp::amp::PortHandlers handlers;
  handlers.on_frame = [finish](Roe<std::vector<uint8_t>> ack) {
    if (!ack) {
      (*finish)(DirectSendFailure::Of(DirectSendErr::NotConfirmed, "Failed to read direct chat ack"));
      return false;
    }
    (*finish)(DirectSendRoe());
    return false;
  };
  port_->Open(
      peer_id, targets_.ReachOf(peer_account_id, peer_id), Remaining(deadline), std::move(handlers),
      [weak, port = port_, envelope_json, finish, settled, session_holder, deadline](mesh::MeshPortOpenRoe opened) {
        auto impl = weak.lock();
        if (!impl || impl->stopped.load(std::memory_order_acquire)) {
          if (opened) {
            *session_holder = opened.value().channel.session;
          }
          (*finish)(DirectSendFailure::Of(DirectSendErr::NotStarted, "amp direct chat service stopped"));
          return;
        }
        if (!opened) {
          (*finish)(WrapOpenFailure(opened.error()));
          return;
        }
        *session_holder = opened.value().channel.session;
        if (!*session_holder || !(*session_holder)->Send(JsonToBody(envelope_json))) {
          (*finish)(DirectSendFailure::Of(DirectSendErr::ChannelFailed, "Failed to send direct chat envelope"));
          return;
        }
        mesh::AmpScheduleUntilSettled(
            PostToIoOf(port->Guest()), settled, deadline,
            [finish]() {
              (*finish)(DirectSendFailure::Of(DirectSendErr::NotConfirmed, "amp direct chat send timed out"));
            },
            PostAfterOf(port->Guest()));
      });
}

} // namespace pp::delivery
