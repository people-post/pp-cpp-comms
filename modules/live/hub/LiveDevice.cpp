#include "live/hub/LiveDevice.h"

#include <utility>
#include "live/types/Names.h"

namespace pp::live {

LiveDevice::LiveDevice() : relay_(std::make_shared<const LiveRelayView>()) {}

LiveDoorway& LiveDevice::BuildDoorway(ILiveTransport& transport) {
  doorway_ = std::make_unique<LiveDoorway>(transport);
  return *doorway_;
}

void LiveDevice::SetRelay(const mesh::MediaRelayAttachPorts& ports) {
  const std::shared_ptr<const LiveRelayView> before = Relay();
  if (before->send) {
    before->send->Close(); // before the old client can go
  }
  auto view = std::make_shared<LiveRelayView>();
  view->ports = ports;
  view->send = ports.relay ? LiveSendPort::ToRelay(*ports.relay) : nullptr;
  std::shared_ptr<const LiveRelayView> published = std::move(view);
  std::lock_guard lock(relay_mu_);
  relay_.swap(published);
}

std::shared_ptr<const LiveRelayView> LiveDevice::Relay() const {
  std::lock_guard lock(relay_mu_);
  return relay_;
}

bool LiveDevice::NotePeerCaps(const std::string& peer_id, const LivePeerCaps& caps) {
  if (peer_id.empty()) {
    return false;
  }
  const bool was = PeerIsMediaRelay(peer_id);
  peer_caps_[peer_id] = caps;
  return caps.media_relay && !was;
}

bool LiveDevice::PeerIsMediaRelay(const std::string& peer_id) const {
  const auto it = peer_caps_.find(peer_id);
  return it != peer_caps_.end() && it->second.media_relay;
}

std::vector<std::string> LiveDevice::MediaRelayPeers() const {
  std::vector<std::string> out;
  for (const auto& [peer_id, caps] : peer_caps_) {
    if (caps.media_relay) {
      out.push_back(peer_id);
    }
  }
  return out;
}

void LiveDevice::Reset() {
  doorway_.reset();
  SetRelay({});
  seat_ = std::make_unique<LiveMediaClaim>();
  peer_caps_.clear();
}

} // namespace pp::live
