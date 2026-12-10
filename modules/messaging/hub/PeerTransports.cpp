#include "messaging/hub/PeerTransports.h"

#include "messaging/attachments/AmpChatBlobTransport.h"
#include "messaging/hub/AmpChatHistoryTransport.h"
#include "common/runtime/AppRuntime.h"
#include "messaging/types/Names.h"

namespace pp::messaging {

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
  if (blob_) {
    blob_->SetProfileDataDir(profile_data_dir_);
  }
}

void PeerTransports::SetContent(std::shared_ptr<CasStore> content) {
  content_ = std::move(content);
  if (blob_) {
    blob_->SetContent(content_);
  }
}

IChatBlobPeerClient* PeerTransports::BlobClient() const {
  return blob_.get();
}

IChatBlobPeerService* PeerTransports::BlobService() const {
  return blob_.get();
}

void PeerTransports::Attach(delivery::PeerPorts& node, delivery::PeerTargets targets, WorkerPost worker_post) {
  if (node_ == &node && history_ && blob_) {
    return; // already attached to this node
  }
  Detach();
  if (!worker_post) {
    worker_post = [](std::function<void()> task) { AppRuntime::PostWorkerNormal(std::move(task)); };
  }
  std::shared_ptr<delivery::PeerPort> blob_port = node.Port(kChatBlobProtocolId, AmpChatBlobTransport::OpenPolicy());
  std::shared_ptr<delivery::PeerPort> history_port =
      node.Port(kChatHistoryProtocolId, AmpChatHistoryTransport::OpenPolicy());
  if (!blob_port || !history_port) {
    log().warning << "Attach: no ports on the node (the mesh is not wired)";
    return;
  }
  node_ = &node;

  auto blob = std::make_unique<AmpChatBlobTransport>(std::move(blob_port), store_, identity_, signing_key_resolver_,
                                                     worker_post);
  blob->SetTargets(targets);
  blob->Start();
  if (!profile_data_dir_.empty()) {
    blob->SetProfileDataDir(profile_data_dir_);
  }
  blob->SetContent(content_);
  blob_ = std::move(blob);

  auto history = std::make_unique<AmpChatHistoryTransport>(std::move(history_port), store_, identity_, psk_store_,
                                                           signing_key_resolver_, worker_post);
  history->SetTargets(std::move(targets));
  history->Start();
  history_ = std::move(history);
  // Delivery's PeerAccess attached direct chat and the account cards on this node just before.
  log().info << "direct chat/history/blob/account-card transport=amp";
}

void PeerTransports::Detach() {
  // The transports stop serving their ports (a port the mesh detached already touches nothing).
  history_.reset();
  blob_.reset();
  node_ = nullptr;
}

} // namespace pp::messaging
