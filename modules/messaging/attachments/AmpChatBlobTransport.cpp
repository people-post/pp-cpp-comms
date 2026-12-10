#include "messaging/attachments/AmpChatBlobTransport.h"

#include "core/people/DevicePeerId.h"
#include "delivery/PeerRequestAuth.h"

#include "mesh/l4/shared/InboundReply.h"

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
#include <vector>
#include "common/ValueJson.h"
#include "messaging/types/Names.h"
#include "mesh/shared/AmpUntilSettled.h"

namespace pp::messaging {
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

std::chrono::milliseconds RemainingTimeout(const Clock::time_point deadline) {
  const auto now = Clock::now();
  if (now >= deadline) {
    return std::chrono::milliseconds(1);
  }
  return std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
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

struct AmpChatBlobTransport::Impl : std::enable_shared_from_this<Impl> {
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
  std::shared_ptr<delivery::PeerPort> port;
  WorkerPost post_worker;
  std::atomic<bool> stopped{true};

  ByteVector CopyDek() const {
    std::lock_guard lock(dek_mutex);
    if (dek.size() != kDataEncryptionKeySize) {
      return {};
    }
    return dek;
  }

  /** A peer's fetch or push channel: kept open for the worker's answer (InboundReply.h). On the io lane. */
  void HandleInbound(pp::amp::PortChannel channel) {
    if (stopped.load(std::memory_order_acquire) || channel.peer_id.empty() || !channel.session) {
      if (channel.session) {
        channel.session->Reset();
      }
      return;
    }
    auto pending_push = std::make_shared<std::optional<ChatBlobRequest>>();
    (void)channel.session->SetPolicy(InboundPolicy());
    // The handler holds its session (nothing else does): a closed session drops its handlers, and the session with them.
    std::shared_ptr<pp::amp::ChannelSession> own = channel.session;
    std::weak_ptr<Impl> weak = weak_from_this();
    channel.session->SetFrameHandler([weak, own, pending_push, remote_peer_id = channel.peer_id,
                                      post_io = delivery::PostToIoOf(port ? port->Guest() : std::nullopt)](
                                         Roe<std::vector<uint8_t>> frame) {
      auto self = weak.lock();
      const std::shared_ptr<pp::amp::ChannelSession>& session = own;
      if (!self || !session || !frame || self->stopped.load(std::memory_order_acquire)) {
        return false;
      }
      auto body = std::move(*frame);

      if (!pending_push->has_value()) {
        const std::string json_utf8(body.begin(), body.end());
        auto root = TryParseObject(json_utf8);
        if (!root) {
          session->Close();
          return false;
        }
        auto request = ChatBlobRequestFromJson(*root);
        if (!request) {
          session->Close();
          return false;
        }
        if (request->op == ChatBlobOp::Push) {
          *pending_push = *request;
          return true;
        }

        // Keep the channel open for the worker (InboundReply.h); `reply` closes it.
        auto reply = mesh::MakeInboundReply(session, post_io);
        RunWorker(self->post_worker, [weak, reply, request = *request, remote_peer_id]() mutable {
          auto impl = weak.lock();
          if (!impl || impl->stopped.load(std::memory_order_acquire)) {
            reply->Close();
            return;
          }
          Impl& in = *impl;
          auto local_identity = in.identity.Get();
          if (!local_identity) {
            reply->Close();
            return;
          }
          const ByteVector dek_copy = in.CopyDek();
          const std::shared_ptr<CasStore> cas = in.CopyContent();
          ChatBlobContentSource content;
          if (!dek_copy.empty() && cas) {
            content.private_plaintext = [&](const std::vector<uint8_t>& content_hash) {
              return LoadAttachmentPlaintext(*cas, content_hash, dek_copy);
            };
          }
          if (cas) {
            content.pinned_public = [&](const ByteVector& content_id) {
              return LoadPinnedPublicCasBytes(*cas, content_id);
            };
          }
          const ChatBlobRequester requester{remote_peer_id, &in.signing_keys, util::NowUnixMs()};
          auto ciphertext = ChatBlobResponder::ServeFetch(in.store, request, local_identity->account_id,
                                                          in.profile_data_dir, content, requester);
          if (ciphertext) {
            reply->Send(std::move(*ciphertext));
          } else {
            // One answer to the peer whatever the reason (no existence oracle); the reason stays here.
            logging::getLogger("AmpChatBlobTransport").info << "chat-blob fetch refused: "
                                                            << ciphertext.error().message;
            const std::string ack_json = DumpJson(RefusalFor(ciphertext.error()));
            reply->Send(JsonToBody(ack_json));
          }
          reply->Close();
        });
        return true;
      }

      const ChatBlobRequest request = **pending_push;
      pending_push->reset();
      auto reply = mesh::MakeInboundReply(session, post_io);
      RunWorker(self->post_worker, [weak, reply, request, remote_peer_id, ciphertext = std::move(body)]() mutable {
        auto impl = weak.lock();
        if (!impl || impl->stopped.load(std::memory_order_acquire)) {
          reply->Close();
          return;
        }
        Impl& in = *impl;
        auto local_identity = in.identity.Get();
        if (!local_identity) {
          const std::string ack_json = DumpJson(ChatBlobAckToJson(false, kChatBlobRefused));
          reply->Send(JsonToBody(ack_json));
          reply->Close();
          return;
        }
        const ChatBlobRequester requester{remote_peer_id, &in.signing_keys, util::NowUnixMs()};
        auto pushed = ChatBlobResponder::ServePush(in.store, request, local_identity->account_id, in.profile_data_dir,
                                                   ciphertext, requester, in.CopyPushGate());
        if (!pushed) {
          logging::getLogger("AmpChatBlobTransport").info << "chat-blob push refused: " << pushed.error().message;
        }
        const std::string ack_json = pushed ? DumpJson(ChatBlobAckToJson(true)) : DumpJson(RefusalFor(pushed.error()));
        reply->Send(JsonToBody(ack_json));
        reply->Close();
      });
      return true;
    });
  }
};

pp::amp::ChannelPolicy AmpChatBlobTransport::OpenPolicy() {
  auto policy = pp::amp::BulkChannelPolicy(/*read_once=*/true);
  policy.read_timeout = kChatBlobOperationTimeout; // the whole operation's time to read its answer
  return policy;
}

pp::amp::ChannelPolicy AmpChatBlobTransport::InboundPolicy() {
  // The client's whole operation deadline: a fetch reply (up to the blob cap) drains
  // outbound-only after Close, with nothing inbound to restart the read clock.
  auto policy = pp::amp::BulkChannelPolicy(/*read_once=*/false);
  policy.read_timeout = kChatBlobOperationTimeout;
  return policy;
}

AmpChatBlobTransport::AmpChatBlobTransport(std::shared_ptr<delivery::PeerPort> port, IThreadStore& store,
                                           IdentityStore& identity, IPeerSigningKeyResolver& signing_keys,
                                           WorkerPost post_worker)
    : impl_(std::make_shared<Impl>(store, identity, signing_keys)),
      port_(std::move(port)),
      post_worker_(std::move(post_worker)) {
  impl_->port = port_;
  impl_->post_worker = post_worker_;
}

AmpChatBlobTransport::~AmpChatBlobTransport() {
  Stop();
}

void AmpChatBlobTransport::SetProfileDataDir(std::string profile_data_dir) {
  impl_->profile_data_dir = std::move(profile_data_dir);
}

void AmpChatBlobTransport::SetPushGate(std::function<bool(const std::string&, uint64_t)> gate) {
  std::lock_guard lock(impl_->gate_mutex);
  impl_->push_gate = std::move(gate);
}

void AmpChatBlobTransport::SetContent(std::shared_ptr<CasStore> content) {
  std::lock_guard lock(impl_->content_mutex);
  impl_->content = std::move(content);
}

Roe<void> AmpChatBlobTransport::SetDek(ByteVector dek) {
  if (dek.size() != kDataEncryptionKeySize) {
    return Error("Invalid DEK size");
  }
  std::lock_guard lock(impl_->dek_mutex);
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

void AmpChatBlobTransport::SetTargets(delivery::PeerTargets targets) {
  targets_ = std::move(targets);
}

void AmpChatBlobTransport::Start() {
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

void AmpChatBlobTransport::Stop() {
  // Idempotent: the destructor Stops again, after the mesh went (the port is detached then: nothing to undo).
  if (!started_) {
    return;
  }
  started_ = false;
  impl_->stopped.store(true, std::memory_order_release);
  port_->StopServing();
}

bool AmpChatBlobTransport::IsPeerReachable(const std::string& peer_identity_value) const {
  // The guest's reads: what the io lane published while the host publishes link state (#816).
  return port_ && !targets_.Pick(port_->Guest(), peer_identity_value).empty();
}

namespace {

/**
 * Open the blob protocol to the PeerId `key` names (`targets`), send `frames` on it, and hand its first answer frame to
 * `answer`; `fail` once for anything else (no PeerId, the open, a send, the deadline). On the io lane after the open.
 */
void OpenAndAsk(const std::shared_ptr<delivery::PeerPort>& port, const delivery::PeerTargets& targets,
                const std::string& key, std::vector<std::vector<uint8_t>> frames, const Clock::time_point deadline,
                std::shared_ptr<std::atomic<bool>> settled,
                std::shared_ptr<std::shared_ptr<pp::amp::ChannelSession>> session_holder,
                std::function<void(std::vector<uint8_t>)> answer, std::function<void(Error)> fail,
                std::function<bool()> stopped) {
  const std::string peer_id = targets.Pick(port->Guest(), key);
  if (peer_id.empty()) {
    fail(Error("Peer-direct endpoint not registered"));
    return;
  }
  pp::amp::PortHandlers handlers;
  handlers.on_frame = [answer, fail](Roe<std::vector<uint8_t>> frame) {
    if (!frame) {
      fail(Error("Failed to read chat-blob answer"));
      return false;
    }
    answer(std::move(*frame));
    return false;
  };
  port->Open(peer_id, targets.ReachOf(key, peer_id), RemainingTimeout(deadline), std::move(handlers),
             [port, frames = std::move(frames), deadline, settled, session_holder, fail,
              stopped](mesh::MeshPortOpenRoe opened) mutable {
               if (opened) {
                 *session_holder = opened.value().channel.session;
               }
               if (stopped()) {
                 fail(Error("amp chat-blob service stopped"));
                 return;
               }
               if (!opened) {
                 fail(Error(opened.error().message));
                 return;
               }
               for (std::vector<uint8_t>& frame : frames) {
                 if (!*session_holder || !(*session_holder)->Send(std::move(frame))) {
                   fail(Error("Failed to send chat-blob request"));
                   return;
                 }
               }
               mesh::AmpScheduleUntilSettled(
                   delivery::PostToIoOf(port->Guest()), settled, deadline,
                   [fail]() { fail(Error("amp chat-blob operation timed out")); },
                   delivery::PostAfterOf(port->Guest()));
             });
}

} // namespace

void AmpChatBlobTransport::FetchChatBlobAsync(const ChatBlobRequest& request,
                                              std::function<void(Roe<std::vector<uint8_t>>)> on_done) {
  auto settled = std::make_shared<std::atomic<bool>>(false);
  auto session_holder = std::make_shared<std::shared_ptr<pp::amp::ChannelSession>>();
  // Every completion below runs on the io lane (a frame, a timeout, an open that failed): the caller's continuation goes
  // to a worker, never runs there. It may fetch from the relay's CDN or decrypt the whole file (#816).
  auto finish = std::make_shared<std::function<void(Roe<std::vector<uint8_t>>)>>(
      [on_done = std::move(on_done), settled, session_holder,
       post_worker = post_worker_](Roe<std::vector<uint8_t>> value) {
        if (settled->exchange(true, std::memory_order_acq_rel)) {
          return;
        }
        if (*session_holder) {
          (*session_holder)->Close();
        }
        RunWorker(post_worker, [on_done, value = std::make_shared<Roe<std::vector<uint8_t>>>(std::move(value))]() {
          if (on_done) {
            on_done(std::move(*value));
          }
        });
      });

  if (!started_) {
    (*finish)(Error("amp chat-blob service not started"));
    return;
  }
  if (!IsPeerReachable(request.peer_identity_value)) {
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
      port_, targets_, request.peer_identity_value, std::move(frames), Clock::now() + kChatBlobOperationTimeout,
      settled, session_holder, [finish](std::vector<uint8_t> frame) { (*finish)(ParseFetchResponseBody(frame)); },
      [finish](Error error) { (*finish)(std::move(error)); },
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
  auto settled = std::make_shared<std::atomic<bool>>(false);
  auto session_holder = std::make_shared<std::shared_ptr<pp::amp::ChannelSession>>();
  auto finish = std::make_shared<std::function<void(Roe<void>)>>(
      [on_done = std::move(on_done), settled, session_holder](Roe<void> value) {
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
    (*finish)(Error("amp chat-blob service not started"));
    return;
  }
  if (!IsPeerReachable(request.peer_identity_value)) {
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
      port_, targets_, request.peer_identity_value, std::move(frames), Clock::now() + kChatBlobOperationTimeout,
      settled, session_holder, [finish](std::vector<uint8_t> frame) { (*finish)(ParsePushAckBody(frame)); },
      [finish](Error error) { (*finish)(std::move(error)); },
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

} // namespace pp::messaging
