#include "messaging/hub/AmpChatHistoryTransport.h"

#include "core/people/DevicePeerId.h"
#include "mesh/l4/shared/InboundReply.h"

#include "messaging/ChatHistoryResponder.h"
#include "delivery/PeerRequestAuth.h"
#include "common/Utilities.h"
#include "delivery/types/MessagingJson.h"
#include "core/error/AppError.h"
#include "delivery/types/MessagingLimits.h"
#include "amp/L3/ChannelPolicy.h"
#include "amp/L3/ChannelSession.h"
#include "amp/link/LinkIdentity.h"

#include <atomic>
#include <chrono>
#include <future>
#include <string>
#include <vector>
#include "common/ValueJson.h"
#include "messaging/types/Names.h"
#include "mesh/shared/AmpUntilSettled.h"

namespace pp::messaging {

namespace {

using Clock = std::chrono::steady_clock;

std::vector<uint8_t> JsonToBody(const std::string& json_utf8) {
  return std::vector<uint8_t>(json_utf8.begin(), json_utf8.end());
}

void RunWorker(const AmpChatHistoryTransport::WorkerPost& post_worker, std::function<void()> task) {
  if (post_worker) {
    post_worker(std::move(task));
  } else {
    task();
  }
}

std::chrono::milliseconds RemainingTimeout(const Clock::time_point deadline) {
  const auto now = Clock::now();
  if (now >= deadline) {
    return std::chrono::milliseconds(1);
  }
  return std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
}

} // namespace

struct AmpChatHistoryTransport::Impl : std::enable_shared_from_this<Impl> {
  Impl(IThreadStore& store_in, IdentityStore& identity_in, IPeerSessionStore& psk_store_in,
       IPeerSigningKeyResolver& signing_keys_in)
      : store(store_in), identity(identity_in), psk_store(psk_store_in), signing_keys(signing_keys_in) {}

  IThreadStore& store;
  IdentityStore& identity;
  IPeerSessionStore& psk_store;
  IPeerSigningKeyResolver& signing_keys;
  std::shared_ptr<delivery::PeerPort> port;
  WorkerPost post_worker;
  std::atomic<bool> stopped{true};

  void ServeRequest(std::shared_ptr<mesh::InboundReply> reply, std::vector<uint8_t> body,
                    const std::string& remote_peer_id) {
    RunWorker(post_worker, [weak = weak_from_this(), reply, remote_peer_id, body = std::move(body)]() mutable {
      auto self = weak.lock();
      if (!self || self->stopped.load(std::memory_order_acquire)) {
        return;
      }
      IThreadStore& store = self->store;
      IdentityStore& identity = self->identity;
      IPeerSessionStore& psk_store = self->psk_store;
      IPeerSigningKeyResolver& signing_keys = self->signing_keys;
      const std::string json_utf8(body.begin(), body.end());
      auto root = TryParseObject(json_utf8);
      if (!root) {
        return;
      }
      auto request = ChatHistoryRequestFromJson(*root);
      if (!request) {
        return;
      }
      auto local_identity = identity.Get();
      if (!local_identity) {
        return;
      }
      const std::string& local_account_id = local_identity->account_id;
      auto local_device = DevicePeerIdFromKey(local_identity->public_key_b64);
      if (!local_device) {
        return;
      }
      auto response = ChatHistoryResponder::Serve(
          store, psk_store, *request, local_account_id, *local_device,
          [&identity](const std::vector<uint8_t>& bytes) { return identity.SignDeviceBytes(bytes); }, remote_peer_id,
          signing_keys, util::NowUnixMs());
      if (!response) {
        // A request this app cannot read (a newer auth version or critical extension) is told so; any other refusal
        // or failure gets no answer.
        if (AppError::IsNewerFormat(response.error())) {
          reply->Send(JsonToBody(DumpJson(UpdateNeededRefusalToJson())));
        }
        return;
      }
      const std::string response_json = DumpJson(ChatHistoryResponseToJson(*response));
      reply->Send(JsonToBody(response_json));
    });
  }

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
         post_io = delivery::PostToIoOf(port ? port->Guest() : std::nullopt)](Roe<std::vector<uint8_t>> frame) {
          auto self = weak.lock();
          const std::shared_ptr<pp::amp::ChannelSession>& session = own;
          if (!self || !session || !frame || self->stopped.load(std::memory_order_acquire)) {
            return false;
          }
          // Keep the channel open for the worker's reply (InboundReply.h); `reply` closes it.
          self->ServeRequest(mesh::MakeInboundReply(session, post_io), std::move(*frame), remote_peer_id);
          return true;
        });
  }
};

pp::amp::ChannelPolicy AmpChatHistoryTransport::OpenPolicy() {
  return pp::amp::ControlJsonChannelPolicy();
}

pp::amp::ChannelPolicy AmpChatHistoryTransport::InboundPolicy() {
  return mesh::InboundReplyPolicy(pp::amp::ControlJsonChannelPolicy());
}

AmpChatHistoryTransport::AmpChatHistoryTransport(std::shared_ptr<delivery::PeerPort> port, IThreadStore& store,
                                                 IdentityStore& identity, IPeerSessionStore& psk_store,
                                                 IPeerSigningKeyResolver& signing_keys, WorkerPost post_worker)
    : impl_(std::make_shared<Impl>(store, identity, psk_store, signing_keys)),
      port_(std::move(port)),
      post_worker_(std::move(post_worker)) {
  impl_->port = port_;
  impl_->post_worker = post_worker_;
}

AmpChatHistoryTransport::~AmpChatHistoryTransport() {
  Stop();
}

void AmpChatHistoryTransport::SetTargets(delivery::PeerTargets targets) {
  targets_ = std::move(targets);
}

void AmpChatHistoryTransport::Start() {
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

void AmpChatHistoryTransport::Stop() {
  // Idempotent: the destructor Stops again, after the mesh went (the port is detached then: nothing to undo).
  if (!started_) {
    return;
  }
  started_ = false;
  impl_->stopped.store(true, std::memory_order_release);
  port_->StopServing();
}

bool AmpChatHistoryTransport::IsPeerReachable(const std::string& peer_identity_value) const {
  // The guest's reads: what the io lane published while the host publishes link state (#816).
  return port_ && !targets_.Pick(port_->Guest(), peer_identity_value).empty();
}

void AmpChatHistoryTransport::FetchChatHistoryAsync(const ChatHistoryRequest& request,
                                                    std::function<void(Roe<ChatHistoryResponse>)> on_done) {
  auto settled = std::make_shared<std::atomic<bool>>(false);
  auto finish_once = std::make_shared<std::function<void(Roe<ChatHistoryResponse>)>>();
  *finish_once = [on_done = std::move(on_done), settled](Roe<ChatHistoryResponse> value) {
    if (settled->exchange(true, std::memory_order_acq_rel)) {
      return;
    }
    if (on_done) {
      on_done(std::move(value));
    }
  };

  if (!started_) {
    (*finish_once)(Error("amp chat-history service not started"));
    return;
  }
  if (!IsPeerReachable(request.peer_identity_value)) {
    (*finish_once)(Error("Peer-direct endpoint not registered"));
    return;
  }

  constexpr auto kFetchTimeout = std::chrono::milliseconds(8000);
  const auto deadline = Clock::now() + kFetchTimeout;
  auto session_holder = std::make_shared<std::shared_ptr<pp::amp::ChannelSession>>();
  auto finish = std::make_shared<std::function<void(Roe<std::string>)>>();
  // A frame, a timeout or a failed open completes on the io lane: the response (up to a page of 100 messages) is parsed
  // on a worker, and the caller's continuation runs there too (#816).
  *finish = [finish_once, session_holder, post_worker = post_worker_](Roe<std::string> value) {
    if (*session_holder) {
      (*session_holder)->Close();
    }
    RunWorker(post_worker, [finish_once, value = std::make_shared<Roe<std::string>>(std::move(value))]() {
      if (!*value) {
        (*finish_once)(value->error());
        return;
      }
      auto root = TryParseObject(**value);
      if (!root) {
        (*finish_once)(Error("Invalid chat-history response JSON"));
        return;
      }
      if (IsUpdateNeededRefusal(*root)) {
        (*finish_once)(Error("chat history: the peer's app cannot read the request (update_needed)"));
        return;
      }
      (*finish_once)(ChatHistoryResponseFromJson(*root));
    });
  };

  const std::string peer_key = request.peer_identity_value;
  auto local = impl_->identity.Get();
  if (!local) {
    (*finish)(local.error());
    return;
  }
  ChatHistoryRequest signed_request = request;
  auto peer_id = local_peer_id_override_.empty() ? DevicePeerIdFromKey(local->public_key_b64)
                                                 : Roe<std::string>(local_peer_id_override_);
  if (!peer_id) {
    (*finish)(peer_id.error());
    return;
  }
  if (auto signed_ok =
          PeerRequestAuth::Sign(signed_request, local->account_id, *peer_id, util::NowUnixMs(),
                                [this](const std::vector<uint8_t>& bytes) { return impl_->identity.SignBytes(bytes); });
      !signed_ok) {
    (*finish)(signed_ok.error());
    return;
  }
  const std::string request_json = DumpJson(ChatHistoryRequestToJson(signed_request));
  const std::string target = targets_.Pick(port_->Guest(), peer_key);
  if (target.empty()) {
    (*finish)(Error("Peer-direct endpoint not registered"));
    return;
  }
  pp::amp::PortHandlers handlers;
  handlers.on_frame = [finish](Roe<std::vector<uint8_t>> frame) {
    if (!frame) {
      (*finish)(Error("Failed to read chat-history response"));
      return false;
    }
    (*finish)(std::string(frame->begin(), frame->end()));
    return false;
  };
  std::weak_ptr<Impl> weak = impl_;
  port_->Open(
      target, targets_.ReachOf(peer_key, target), RemainingTimeout(deadline), std::move(handlers),
      [weak, port = port_, request_json, finish, settled, session_holder, deadline](mesh::MeshPortOpenRoe opened) {
        if (opened) {
          *session_holder = opened.value().channel.session;
        }
        auto impl = weak.lock();
        if (!impl || impl->stopped.load(std::memory_order_acquire)) {
          (*finish)(Error("amp chat-history service stopped"));
          return;
        }
        if (!opened) {
          (*finish)(Error(opened.error().message));
          return;
        }
        if (!*session_holder || !(*session_holder)->Send(JsonToBody(request_json))) {
          (*finish)(Error("Failed to send chat-history request"));
          return;
        }
        mesh::AmpScheduleUntilSettled(
            delivery::PostToIoOf(port->Guest()), settled, deadline,
            [finish]() { (*finish)(Error("amp chat-history fetch timed out")); }, delivery::PostAfterOf(port->Guest()));
      });
}

Roe<ChatHistoryResponse> AmpChatHistoryTransport::FetchChatHistory(const ChatHistoryRequest& request) {
  auto result_promise = std::make_shared<std::promise<Roe<ChatHistoryResponse>>>();
  auto result_future = result_promise->get_future();
  constexpr auto kFetchTimeout = std::chrono::milliseconds(8000);
  const auto deadline = Clock::now() + kFetchTimeout;

  FetchChatHistoryAsync(request, [result_promise](Roe<ChatHistoryResponse> value) {
    try {
      result_promise->set_value(std::move(value));
    } catch (const std::future_error&) {
    }
  });

  // A worker thread waits; the mesh's driver runs the lane meanwhile.
  if (result_future.wait_until(deadline) != std::future_status::ready) {
    return Error("amp chat-history fetch timed out");
  }
  return result_future.get();
}

} // namespace pp::messaging
