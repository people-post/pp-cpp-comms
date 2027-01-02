#include "net_binding/AmpChatHistoryTransport.h"

#include "core/people/DevicePeerId.h"
#include "net_binding/AmpLane.h"
#include "peer_rpc/PeerRpc.h"

#include "messaging/ChatHistoryResponder.h"
#include "delivery/PeerRequestAuth.h"
#include "common/Utilities.h"
#include "delivery/types/MessagingJson.h"
#include "core/error/AppError.h"
#include "delivery/types/MessagingLimits.h"
#include "amp/L3/ChannelPolicy.h"
#include "amp/link/LinkIdentity.h"

#include <atomic>
#include <chrono>
#include <future>
#include <string>
#include <utility>
#include <vector>
#include "common/ValueJson.h"
#include "net_binding/types/Names.h"

namespace pp::net_binding {

namespace {

using Clock = std::chrono::steady_clock;

/** What every call of a stopped transport answers. */
constexpr const char* kDetached = "amp chat-history: detached";

Error DetachedError() {
  return Error(kDetached);
}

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

} // namespace

struct AmpChatHistoryTransport::Impl {
  Impl(IThreadStore& store_in, IdentityStore& identity_in, IPeerSessionStore& psk_store_in,
       IPeerSigningKeyResolver& signing_keys_in)
      : store(store_in), identity(identity_in), psk_store(psk_store_in), signing_keys(signing_keys_in) {}

  IThreadStore& store;
  IdentityStore& identity;
  IPeerSessionStore& psk_store;
  IPeerSigningKeyResolver& signing_keys;
  std::function<int64_t()> own_card_at; // set before Start
  std::atomic<bool> stopped{true};
  std::unique_ptr<peer_rpc::PeerRpcServer> server;

  /** A peer's request (on the worker): a page of the thread, an update_needed refusal, or no answer. */
  void Serve(const std::vector<uint8_t>& body, const std::string& remote_peer_id,
             const std::shared_ptr<peer_rpc::PeerRpcReply>& reply) {
    if (stopped.load(std::memory_order_acquire)) {
      return;
    }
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
        [this](const std::vector<uint8_t>& bytes) { return identity.SignDeviceBytes(bytes); },
        own_card_at ? own_card_at() : 0, remote_peer_id, signing_keys, util::NowUnixMs(),
        InboundPolicy().max_message_bytes);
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
  }
};

pp::amp::ChannelPolicy AmpChatHistoryTransport::OpenPolicy() {
  // History sync takes only what chat, calls and files leave (pp-specs traffic-classes TC001).
  pp::amp::ChannelPolicy policy = pp::amp::ControlJsonChannelPolicy();
  policy.traffic = net_binding::AmpTrafficClassOf(kLane);
  return policy;
}

pp::amp::ChannelPolicy AmpChatHistoryTransport::InboundPolicy() {
  return amp::InboundReplyPolicy(OpenPolicy());
}

AmpChatHistoryTransport::AmpChatHistoryTransport(std::shared_ptr<peer_rpc::PeerPort> port, IThreadStore& store,
                                                 IdentityStore& identity, IPeerSessionStore& psk_store,
                                                 IPeerSigningKeyResolver& signing_keys, WorkerPost post_worker)
    : impl_(std::make_shared<Impl>(store, identity, psk_store, signing_keys)),
      post_worker_(std::move(post_worker)),
      port_(std::move(port)) {
  std::weak_ptr<Impl> weak = impl_;
  impl_->server = std::make_unique<peer_rpc::PeerRpcServer>(peer_rpc::PeerRpcServer::Options{
      .inbound_policy = InboundPolicy(),
      .handler =
          [weak](std::vector<std::vector<uint8_t>> frames, const std::string& remote_peer_id,
                 std::shared_ptr<peer_rpc::PeerRpcReply> reply) {
            if (auto impl = weak.lock()) {
              impl->Serve(frames.front(), remote_peer_id, reply);
            }
          },
      .post_worker = post_worker_});
}

AmpChatHistoryTransport::~AmpChatHistoryTransport() {
  Stop();
}

void AmpChatHistoryTransport::SetTargets(peer_rpc::PeerTargets targets) {
  std::lock_guard lock(wire_mutex_);
  if (phase_ != Phase::Stopped) {
    targets_ = std::move(targets);
  }
}

void AmpChatHistoryTransport::SetOwnCardAt(std::function<int64_t()> own_card_at) {
  impl_->own_card_at = std::move(own_card_at);
}

AmpChatHistoryTransport::Wire AmpChatHistoryTransport::CopyWire() const {
  std::lock_guard lock(wire_mutex_);
  return Wire{.phase = phase_, .port = port_, .targets = targets_};
}

void AmpChatHistoryTransport::Start() {
  std::shared_ptr<peer_rpc::PeerPort> port;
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

void AmpChatHistoryTransport::Stop() {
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
  // The port and the targets' hooks go with `wire`, outside the lock.
}

bool AmpChatHistoryTransport::IsPeerReachable(const std::string& peer_identity_value) const {
  // The guest's reads: what the io lane published while the host publishes link state.
  const Wire wire = CopyWire();
  return wire.port && !wire.targets.Pick(wire.port->Guest(), peer_identity_value).empty();
}

void AmpChatHistoryTransport::FetchChatHistoryAsync(const ChatHistoryRequest& request,
                                                    std::function<void(Roe<ChatHistoryResponse>)> on_done) {
  const Wire wire = CopyWire();
  if (wire.phase == Phase::Stopped) {
    // A shell answers at once, on the caller's thread (never the io lane), touching nothing.
    if (on_done) {
      on_done(DetachedError());
    }
    return;
  }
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

  if (wire.phase != Phase::Started || !wire.port) {
    (*finish_once)(Error("amp chat-history service not started"));
    return;
  }
  if (wire.targets.Pick(wire.port->Guest(), request.peer_identity_value).empty()) {
    (*finish_once)(Error("Peer-direct endpoint not registered"));
    return;
  }

  auto finish = std::make_shared<std::function<void(Roe<std::string>)>>();
  // A frame, a timeout or a failed open completes on the io lane: the response (up to a page of 100 messages) is parsed
  // on a worker, and the caller's continuation runs there too.
  auto answered_by = std::make_shared<std::string>(); // the PeerId the channel is opened to
  *finish = [finish_once, answered_by, post_worker = post_worker_](Roe<std::string> value) {
    RunWorker(post_worker, [finish_once, answered_by, value = std::make_shared<Roe<std::string>>(std::move(value))]() {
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
      auto response = ChatHistoryResponseFromJson(*root);
      if (response) {
        response->answered_by = *answered_by;
      }
      (*finish_once)(std::move(response));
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
  const std::string target = wire.targets.PickToOpen(wire.port->Guest(), peer_key);
  if (target.empty()) {
    (*finish)(Error("Peer-direct endpoint not registered"));
    return;
  }
  *answered_by = target;
  constexpr auto kFetchTimeout = std::chrono::milliseconds(8000);
  std::weak_ptr<Impl> weak = impl_;
  peer_rpc::AskPeer(wire.port,
                    peer_rpc::PeerRpcRequest{.peer_id = target,
                                             .reach = wire.targets.ReachOf(peer_key, target),
                                             .frames = {JsonToBody(request_json)},
                                             .timeout = kFetchTimeout},
                    [weak, finish](peer_rpc::PeerRpcRoe answer) {
                      auto impl = weak.lock();
                      if (!impl || impl->stopped.load(std::memory_order_acquire)) {
                        (*finish)(DetachedError());
                        return;
                      }
                      if (!answer) {
                        (*finish)(Error("amp chat-history: " + answer.error().message));
                        return;
                      }
                      (*finish)(std::string(answer.value().begin(), answer.value().end()));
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

} // namespace pp::net_binding
