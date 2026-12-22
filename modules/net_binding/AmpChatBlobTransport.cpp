#include "net_binding/AmpChatBlobTransport.h"

#include "core/people/DevicePeerId.h"
#include "delivery/PeerRequestAuth.h"

#include "net_binding/AmpLane.h"
#include "peer_rpc/PeerRpc.h"

#include "core/crypto/CryptoConstants.h"
#include "content/CasLibrary.h"
#include "messaging/ChatBlobResponder.h"
#include "messaging/attachments/AttachmentContent.h"
#include "delivery/types/MessagingJson.h"
#include "core/error/AppError.h"
#include "mesh/l4/shared/ProductChannelPolicies.h"
#include "amp/L3/ChannelSession.h"
#include "amp/link/LinkIdentity.h"

#include <atomic>
#include <chrono>
#include <future>
#include <mutex>
#include <optional>
#include <sodium.h>
#include <string>
#include <utility>
#include <vector>
#include "common/ValueJson.h"
#include "net_binding/types/Names.h"

namespace pp::net_binding {
namespace {

using Clock = std::chrono::steady_clock;
constexpr auto kChatBlobOperationTimeout = std::chrono::milliseconds(15000);

std::vector<uint8_t> JsonToBody(const std::string& json_utf8) {
  return std::vector<uint8_t>(json_utf8.begin(), json_utf8.end());
}

void RunWorker(const AmpChatBlobTransport::WorkerPost& post_worker, std::function<void()> task) {
  if (post_worker) {
    post_worker(std::move(task));
  } else {
    task();
  }
}

Roe<std::vector<uint8_t>> ParseFetchResponseBody(const std::vector<uint8_t>& body) {
  if (body.empty()) {
    return Error("Empty chat-blob fetch response");
  }
  if (body.front() == '{') {
    const std::string json_utf8(body.begin(), body.end());
    auto root = TryParseObject(json_utf8);
    if (root && root->contains("ok")) {
      if (root->getIf<bool>("ok").value_or(false)) {
        return Error("Unexpected chat-blob ack on fetch");
      }
      if (IsUpdateNeededRefusal(*root)) {
        return Error("chat-blob: the peer's app cannot read the request (update_needed)");
      }
      if (auto err = root->getString("error")) {
        return Error(*err);
      }
      return Error("Chat-blob fetch failed");
    }
  }
  return body;
}

Roe<void> ParsePushAckBody(const std::vector<uint8_t>& body) {
  if (body.empty()) {
    return Error("Empty chat-blob push ack");
  }
  const std::string json_utf8(body.begin(), body.end());
  auto root = TryParseObject(json_utf8);
  if (!root || !root->contains("ok")) {
    return Error("Invalid chat-blob push ack");
  }
  if (!root->getIf<bool>("ok").value_or(false)) {
    if (IsUpdateNeededRefusal(*root)) {
      return Error("chat-blob: the peer's app cannot read the request (update_needed)");
    }
    if (auto err = root->getString("error")) {
      return Error(*err);
    }
    return Error("Chat-blob push rejected");
  }
  return {};
}

/** What every call of a stopped transport answers. */
constexpr const char* kDetached = "amp chat-blob: detached";

Error DetachedError() {
  return Error(kDetached);
}

/** The one refusal a peer sees (the reason is logged here, not told to the asker). */
constexpr const char* kChatBlobRefused = "Not available";

/** That refusal — or, for a request this app cannot read (PeerRequestAuth v2), `update_needed`. */
Object RefusalFor(const Error& error) {
  return AppError::IsNewerFormat(error) ? UpdateNeededRefusalToJson() : ChatBlobAckToJson(false, kChatBlobRefused);
}

/** Sign a peer request as this device's account, for this device's link (PeerRequestAuth). */
Roe<ChatBlobRequest> SignedForSend(ChatBlobRequest request, IdentityStore& identity, const std::string& peer_override) {
  auto local = identity.Get();
  if (!local) {
    return local.error();
  }
  auto peer_id = peer_override.empty() ? DevicePeerIdFromKey(local->public_key_b64) : Roe<std::string>(peer_override);
  if (!peer_id) {
    return peer_id.error();
  }
  if (auto signed_ok =
          PeerRequestAuth::Sign(request, local->account_id, *peer_id, util::NowUnixMs(),
                                [&identity](const std::vector<uint8_t>& bytes) { return identity.SignBytes(bytes); });
      !signed_ok) {
    return signed_ok.error();
  }
  return request;
}

} // namespace

struct AmpChatBlobTransport::Impl {
  Impl(IThreadStore& store_in, IdentityStore& identity_in, IPeerSigningKeyResolver& signing_keys_in)
      : store(store_in), identity(identity_in), signing_keys(signing_keys_in) {}

  IThreadStore& store;
  IdentityStore& identity;
  IPeerSigningKeyResolver& signing_keys;
  std::string profile_data_dir;
  ByteVector dek;
  mutable std::mutex content_mutex;
  std::shared_ptr<CasStore> content;
  std::shared_ptr<CasStore> CopyContent() const {
    std::lock_guard lock(content_mutex);
    return content;
  }
  mutable std::mutex dek_mutex;
  mutable std::mutex gate_mutex;
  ChatBlobPushGate push_gate;
  ChatBlobPushGate CopyPushGate() const {
    std::lock_guard lock(gate_mutex);
    return push_gate;
  }
  std::atomic<bool> stopped{true};
  /** Stopped for good (Stop): the setters keep nothing from then on. Set before each is cleared, under its mutex. */
  std::atomic<bool> detached{false};

  ByteVector CopyDek() const {
    std::lock_guard lock(dek_mutex);
    if (dek.size() != kDataEncryptionKeySize) {
      return {};
    }
    return dek;
  }

  std::unique_ptr<peer_rpc::PeerRpcServer> server;

  /** A request's frames (on the io lane, from its first): a push is its request, then its bytes; 0 for a malformed one. */
  static size_t FrameCount(const std::vector<uint8_t>& first) {
    auto root = TryParseObject(std::string(first.begin(), first.end()));
    if (!root) {
      return 0;
    }
    auto request = ChatBlobRequestFromJson(*root);
    if (!request) {
      return 0;
    }
    return request->op == ChatBlobOp::Push ? 2 : 1;
  }

  /** A peer's fetch or push (on the worker): one answer, then the channel closes. */
  void Serve(std::vector<std::vector<uint8_t>> frames, const std::string& remote_peer_id,
             const std::shared_ptr<peer_rpc::PeerRpcReply>& reply) {
    if (stopped.load(std::memory_order_acquire) || frames.empty()) {
      return;
    }
    auto root = TryParseObject(std::string(frames.front().begin(), frames.front().end()));
    if (!root) {
      return;
    }
    auto request = ChatBlobRequestFromJson(*root);
    if (!request) {
      return;
    }
    if (frames.size() == 2) {
      ServePush(*request, std::move(frames[1]), remote_peer_id, reply);
    } else {
      ServeFetch(*request, remote_peer_id, reply);
    }
  }

  void ServeFetch(const ChatBlobRequest& request, const std::string& remote_peer_id,
                  const std::shared_ptr<peer_rpc::PeerRpcReply>& reply) {
    auto local_identity = identity.Get();
    if (!local_identity) {
      return;
    }
    const ByteVector dek_copy = CopyDek();
    const std::shared_ptr<CasStore> cas = CopyContent();
    ChatBlobContentSource content;
    if (!dek_copy.empty() && cas) {
      content.private_plaintext = [&](const std::vector<uint8_t>& content_hash) {
        return LoadAttachmentPlaintext(*cas, content_hash, dek_copy);
      };
    }
    if (cas) {
      content.pinned_public = [&](const ByteVector& content_id) { return LoadPinnedPublicCasBytes(*cas, content_id); };
    }
    const ChatBlobRequester requester{remote_peer_id, &signing_keys, util::NowUnixMs()};
    auto ciphertext =
        ChatBlobResponder::ServeFetch(store, request, local_identity->account_id, profile_data_dir, content, requester);
    if (ciphertext) {
      reply->Send(std::move(*ciphertext));
    } else {
      // One answer to the peer whatever the reason (no existence oracle); the reason stays here.
      logging::getLogger("AmpChatBlobTransport").info << "chat-blob fetch refused: " << ciphertext.error().message;
      const std::string ack_json = DumpJson(RefusalFor(ciphertext.error()));
      reply->Send(JsonToBody(ack_json));
    }
  }

  void ServePush(const ChatBlobRequest& request, std::vector<uint8_t> ciphertext, const std::string& remote_peer_id,
                 const std::shared_ptr<peer_rpc::PeerRpcReply>& reply) {
    auto local_identity = identity.Get();
    if (!local_identity) {
      const std::string ack_json = DumpJson(ChatBlobAckToJson(false, kChatBlobRefused));
      reply->Send(JsonToBody(ack_json));
      return;
    }
    const ChatBlobRequester requester{remote_peer_id, &signing_keys, util::NowUnixMs()};
    auto pushed = ChatBlobResponder::ServePush(store, request, local_identity->account_id, profile_data_dir, ciphertext,
                                               requester, CopyPushGate());
    if (!pushed) {
      logging::getLogger("AmpChatBlobTransport").info << "chat-blob push refused: " << pushed.error().message;
    }
    const std::string ack_json = pushed ? DumpJson(ChatBlobAckToJson(true)) : DumpJson(RefusalFor(pushed.error()));
    reply->Send(JsonToBody(ack_json));
  }
};

pp::amp::ChannelPolicy AmpChatBlobTransport::OpenPolicy() {
  auto policy = pp::amp::BulkChannelPolicy(/*read_once=*/true);
  policy.traffic = net_binding::AmpTrafficClassOf(kLane);
  policy.read_timeout = kChatBlobOperationTimeout; // the whole operation's time to read its answer
  return policy;
}

pp::amp::ChannelPolicy AmpChatBlobTransport::InboundPolicy() {
  // The client's whole operation deadline: a fetch reply (up to the blob cap) drains
  // outbound-only after Close, with nothing inbound to restart the read clock.
  auto policy = pp::amp::BulkChannelPolicy(/*read_once=*/false);
  policy.traffic = net_binding::AmpTrafficClassOf(kLane);
  policy.read_timeout = kChatBlobOperationTimeout;
  return policy;
}

AmpChatBlobTransport::AmpChatBlobTransport(std::shared_ptr<peer_rpc::PeerPort> port, IThreadStore& store,
                                           IdentityStore& identity, IPeerSigningKeyResolver& signing_keys,
                                           WorkerPost post_worker)
    : impl_(std::make_shared<Impl>(store, identity, signing_keys)),
      post_worker_(std::move(post_worker)),
      port_(std::move(port)) {
  std::weak_ptr<Impl> weak = impl_;
  impl_->server = std::make_unique<peer_rpc::PeerRpcServer>(peer_rpc::PeerRpcServer::Options{
      .inbound_policy = InboundPolicy(),
      .handler =
          [weak](std::vector<std::vector<uint8_t>> frames, const std::string& remote_peer_id,
                 std::shared_ptr<peer_rpc::PeerRpcReply> reply) {
            if (auto impl = weak.lock()) {
              impl->Serve(std::move(frames), remote_peer_id, reply);
            }
          },
      .post_worker = post_worker_,
      .frame_count = &Impl::FrameCount});
}

AmpChatBlobTransport::~AmpChatBlobTransport() {
  Stop();
}

void AmpChatBlobTransport::SetProfileDataDir(std::string profile_data_dir) {
  impl_->profile_data_dir = std::move(profile_data_dir);
}

void AmpChatBlobTransport::SetPushGate(std::function<bool(const std::string&, uint64_t)> gate) {
  std::lock_guard lock(impl_->gate_mutex);
  if (impl_->detached.load(std::memory_order_acquire)) {
    return; // a shell keeps no callback into its owner's side
  }
  impl_->push_gate = std::move(gate);
}

void AmpChatBlobTransport::SetContent(std::shared_ptr<CasStore> content) {
  std::lock_guard lock(impl_->content_mutex);
  if (impl_->detached.load(std::memory_order_acquire)) {
    return;
  }
  impl_->content = std::move(content);
}

Roe<void> AmpChatBlobTransport::SetDek(ByteVector dek) {
  if (dek.size() != kDataEncryptionKeySize) {
    return Error("Invalid DEK size");
  }
  std::lock_guard lock(impl_->dek_mutex);
  if (impl_->detached.load(std::memory_order_acquire)) {
    // A shell keeps no key: this one is wiped and reported, never refused. A refusal would lock the whole profile
    // again (the key's engine locks on any consumer's refusal), so a missed unregister would stop the right PIN
    // from opening it; the report names the missed unregister instead.
    sodium_memzero(dek.data(), dek.size());
    logging::getLogger("AmpChatBlobTransport").error
        << "chat-blob: a stopped transport was handed the profile key (still registered for it): wiped";
    return {};
  }
  if (!impl_->dek.empty()) {
    sodium_memzero(impl_->dek.data(), impl_->dek.size());
  }
  impl_->dek = std::move(dek);
  return {};
}

void AmpChatBlobTransport::ClearDek() {
  std::lock_guard lock(impl_->dek_mutex);
  if (!impl_->dek.empty()) {
    sodium_memzero(impl_->dek.data(), impl_->dek.size());
    impl_->dek.clear();
  }
}

bool AmpChatBlobTransport::HoldsDekForTest() const {
  std::lock_guard lock(impl_->dek_mutex);
  return !impl_->dek.empty();
}

void AmpChatBlobTransport::SetTargets(peer_rpc::PeerTargets targets) {
  std::lock_guard lock(wire_mutex_);
  if (phase_ != Phase::Stopped) {
    targets_ = std::move(targets);
  }
}

AmpChatBlobTransport::Wire AmpChatBlobTransport::CopyWire() const {
  std::lock_guard lock(wire_mutex_);
  return Wire{.phase = phase_, .port = port_, .targets = targets_};
}

void AmpChatBlobTransport::Start() {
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

void AmpChatBlobTransport::Stop() {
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
  impl_->detached.store(true, std::memory_order_release);
  impl_->stopped.store(true, std::memory_order_release);
  if (was_started) {
    impl_->server->Stop(); // the server lets go of its port too
  }
  {
    std::lock_guard lock(impl_->gate_mutex);
    impl_->push_gate = nullptr;
  }
  {
    std::lock_guard lock(impl_->content_mutex);
    impl_->content.reset();
  }
  ClearDek();
  // The port and the targets' hooks go with `wire`, outside the lock.
}

bool AmpChatBlobTransport::IsPeerReachable(const std::string& peer_identity_value) const {
  // The guest's reads: what the io lane published while the host publishes link state.
  const Wire wire = CopyWire();
  return wire.port && !wire.targets.Pick(wire.port->Guest(), peer_identity_value).empty();
}

namespace {

/**
 * Ask the PeerId `key` names (`targets`) on the blob protocol with `frames`; `done` once, with its first answer frame or
 * why there is none (no PeerId, the open, a send, the deadline, the service stopped).
 */
void OpenAndAsk(const std::shared_ptr<peer_rpc::PeerPort>& port, const peer_rpc::PeerTargets& targets,
                const std::string& key, std::vector<std::vector<uint8_t>> frames,
                std::function<void(Roe<std::vector<uint8_t>>)> done, std::function<bool()> stopped) {
  const std::string peer_id = targets.Pick(port->Guest(), key);
  if (peer_id.empty()) {
    done(Error("Peer-direct endpoint not registered"));
    return;
  }
  peer_rpc::AskPeer(port,
                    peer_rpc::PeerRpcRequest{.peer_id = peer_id,
                                             .reach = targets.ReachOf(key, peer_id),
                                             .frames = std::move(frames),
                                             .timeout = kChatBlobOperationTimeout},
                    [done = std::move(done), stopped = std::move(stopped)](peer_rpc::PeerRpcRoe answer) {
                      if (stopped()) {
                        done(DetachedError());
                      } else if (!answer) {
                        done(Error("amp chat-blob: " + answer.error().message));
                      } else {
                        done(std::move(answer.value()));
                      }
                    });
}

} // namespace

void AmpChatBlobTransport::FetchChatBlobAsync(const ChatBlobRequest& request,
                                              std::function<void(Roe<std::vector<uint8_t>>)> on_done) {
  const Wire wire = CopyWire();
  if (wire.phase == Phase::Stopped) {
    // A shell answers at once, on the caller's thread (never the io lane), touching nothing.
    if (on_done) {
      on_done(DetachedError());
    }
    return;
  }
  // Every completion below runs on the io lane (a frame, a timeout, an open that failed): the caller's continuation
  // goes to a worker, never runs there. It may fetch from the relay's CDN or decrypt the whole file.
  auto finish = std::make_shared<std::function<void(Roe<std::vector<uint8_t>>)>>(
      [on_done = std::move(on_done), post_worker = post_worker_](Roe<std::vector<uint8_t>> value) {
        RunWorker(post_worker, [on_done, value = std::make_shared<Roe<std::vector<uint8_t>>>(std::move(value))]() {
          if (on_done) {
            on_done(std::move(*value));
          }
        });
      });

  if (wire.phase != Phase::Started || !wire.port) {
    (*finish)(Error("amp chat-blob service not started"));
    return;
  }
  if (wire.targets.Pick(wire.port->Guest(), request.peer_identity_value).empty()) {
    (*finish)(Error("Peer-direct endpoint not registered"));
    return;
  }
  auto signed_request = SignedForSend(request, impl_->identity, local_peer_id_override_);
  if (!signed_request) {
    (*finish)(signed_request.error());
    return;
  }
  std::vector<std::vector<uint8_t>> frames;
  frames.push_back(JsonToBody(DumpJson(ChatBlobRequestToJson(*signed_request))));
  std::weak_ptr<Impl> weak = impl_;
  OpenAndAsk(
      wire.port, wire.targets, request.peer_identity_value, std::move(frames),
      [finish](Roe<std::vector<uint8_t>> frame) {
        (*finish)(frame ? ParseFetchResponseBody(*frame) : Roe<std::vector<uint8_t>>(frame.error()));
      },
      [weak]() {
        auto impl = weak.lock();
        return !impl || impl->stopped.load(std::memory_order_acquire);
      });
}

Roe<std::vector<uint8_t>> AmpChatBlobTransport::FetchChatBlob(const ChatBlobRequest& request) {
  auto result_promise = std::make_shared<std::promise<Roe<std::vector<uint8_t>>>>();
  auto result_future = result_promise->get_future();
  const auto deadline = Clock::now() + kChatBlobOperationTimeout;
  FetchChatBlobAsync(request, [result_promise](Roe<std::vector<uint8_t>> value) {
    try {
      result_promise->set_value(std::move(value));
    } catch (const std::future_error&) {
    }
  });
  // A worker thread waits; the mesh's driver runs the lane meanwhile.
  if (result_future.wait_until(deadline) != std::future_status::ready) {
    return Error("amp chat-blob fetch timed out");
  }
  return result_future.get();
}

void AmpChatBlobTransport::PushChatBlobAsync(const ChatBlobRequest& request, const std::vector<uint8_t>& ciphertext,
                                             std::function<void(Roe<void>)> on_done) {
  auto finish = std::make_shared<std::function<void(Roe<void>)>>([on_done = std::move(on_done)](Roe<void> value) {
    if (on_done) {
      on_done(std::move(value));
    }
  });

  const Wire wire = CopyWire();
  if (wire.phase == Phase::Stopped) {
    (*finish)(DetachedError()); // at once: a shell touches nothing
    return;
  }
  if (wire.phase != Phase::Started || !wire.port) {
    (*finish)(Error("amp chat-blob service not started"));
    return;
  }
  if (wire.targets.Pick(wire.port->Guest(), request.peer_identity_value).empty()) {
    (*finish)(Error("Peer-direct endpoint not registered"));
    return;
  }
  if (ciphertext.empty()) {
    (*finish)(Error("Empty chat-blob push body"));
    return;
  }
  auto signed_request = SignedForSend(request, impl_->identity, local_peer_id_override_);
  if (!signed_request) {
    (*finish)(signed_request.error());
    return;
  }
  std::vector<std::vector<uint8_t>> frames;
  frames.push_back(JsonToBody(DumpJson(ChatBlobRequestToJson(*signed_request))));
  frames.push_back(ciphertext);
  std::weak_ptr<Impl> weak = impl_;
  OpenAndAsk(
      wire.port, wire.targets, request.peer_identity_value, std::move(frames),
      [finish](Roe<std::vector<uint8_t>> frame) {
        (*finish)(frame ? ParsePushAckBody(*frame) : Roe<void>(frame.error()));
      },
      [weak]() {
        auto impl = weak.lock();
        return !impl || impl->stopped.load(std::memory_order_acquire);
      });
}

Roe<void> AmpChatBlobTransport::PushChatBlob(const ChatBlobRequest& request, const std::vector<uint8_t>& ciphertext) {
  auto result_promise = std::make_shared<std::promise<Roe<void>>>();
  auto result_future = result_promise->get_future();
  const auto deadline = Clock::now() + kChatBlobOperationTimeout;
  PushChatBlobAsync(request, ciphertext, [result_promise](Roe<void> value) {
    try {
      result_promise->set_value(std::move(value));
    } catch (const std::future_error&) {
    }
  });
  // A worker thread waits; the mesh's driver runs the lane meanwhile.
  if (result_future.wait_until(deadline) != std::future_status::ready) {
    return Error("amp chat-blob push timed out");
  }
  return result_future.get();
}

} // namespace pp::net_binding
