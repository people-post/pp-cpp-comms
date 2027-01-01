#include "net_binding/PeerTransports.h"

#include "net_binding/AmpChatBlobTransport.h"
#include "net_binding/AmpChatHistoryTransport.h"
#include "common/runtime/AppRuntime.h"
#include "net_binding/types/Names.h"

namespace pp::net_binding {

PeerTransports::PeerTransports(IThreadStore& store, IdentityStore& identity,
                               IPeerSigningKeyResolver& signing_key_resolver, IPeerSessionStore& psk_store)
    : store_(store), identity_(identity), signing_key_resolver_(signing_key_resolver), psk_store_(psk_store) {
  redirectLogger("PeerTransports");
}

PeerTransports::~PeerTransports() {
  Detach();
}

void PeerTransports::SetProfileDataDir(std::string profile_data_dir) {
  profile_data_dir_ = std::move(profile_data_dir);
  if (const auto blob = Blob()) {
    blob->SetProfileDataDir(profile_data_dir_);
  }
}

void PeerTransports::SetContent(std::shared_ptr<CasStore> content) {
  content_ = std::move(content);
  if (const auto blob = Blob()) {
    blob->SetContent(content_);
  }
}

std::shared_ptr<AmpChatBlobTransport> PeerTransports::Blob() const {
  std::lock_guard lock(mutex_);
  return blob_;
}

std::shared_ptr<IChatHistoryPeerClient> PeerTransports::History() const {
  std::lock_guard lock(mutex_);
  return history_;
}

std::shared_ptr<IChatBlobPeerClient> PeerTransports::BlobClient() const {
  return Blob();
}

std::shared_ptr<IChatBlobPeerService> PeerTransports::BlobService() const {
  return Blob();
}

void PeerTransports::SetOwnCardAt(std::function<int64_t()> own_card_at) {
  own_card_at_ = std::move(own_card_at);
}

void PeerTransports::Attach(peer_rpc::PeerPorts& node, peer_rpc::PeerTargets targets, WorkerPost worker_post) {
  if (node_ == &node && History() && BlobClient()) {
    return; // already attached to this node
  }
  Detach();
  if (!worker_post) {
    worker_post = [](std::function<void()> task) { AppRuntime::PostWorkerNormal(std::move(task)); };
  }
  std::shared_ptr<peer_rpc::PeerPort> blob_port = node.Port(kChatBlobProtocolId, AmpChatBlobTransport::OpenPolicy());
  std::shared_ptr<peer_rpc::PeerPort> history_port =
      node.Port(kChatHistoryProtocolId, AmpChatHistoryTransport::OpenPolicy());
  if (!blob_port || !history_port) {
    log().warning << "Attach: no ports on the node (the mesh is not wired)";
    return;
  }
  node_ = &node;

  auto blob = std::make_shared<AmpChatBlobTransport>(std::move(blob_port), store_, identity_, signing_key_resolver_,
                                                     worker_post);
  blob->SetTargets(targets);
  blob->Start();
  if (!profile_data_dir_.empty()) {
    blob->SetProfileDataDir(profile_data_dir_);
  }
  blob->SetContent(content_);

  auto history = std::make_shared<AmpChatHistoryTransport>(std::move(history_port), store_, identity_, psk_store_,
                                                           signing_key_resolver_, worker_post);
  history->SetTargets(std::move(targets));
  history->SetOwnCardAt(own_card_at_);
  history->Start();
  {
    std::lock_guard lock(mutex_);
    blob_ = std::move(blob);
    history_ = std::move(history);
  }
  // Delivery's PeerAccess attached direct chat and the account cards on this node just before.
  log().info << "direct chat/history/blob/account-card transport=amp";
}

void PeerTransports::Detach() {
  std::shared_ptr<AmpChatHistoryTransport> history;
  std::shared_ptr<AmpChatBlobTransport> blob;
  {
    std::lock_guard lock(mutex_);
    history = std::move(history_);
    blob = std::move(blob_);
  }
  // Empty shells from here (rule 2): they stop serving their ports and let go of them (a port the mesh detached
  // already touches nothing). A job still holding one frees it when it ends (rule 3); nothing here waits for it.
  if (history) {
    history->Stop();
  }
  if (blob) {
    blob->Stop();
  }
  node_ = nullptr;
}

} // namespace pp::net_binding
