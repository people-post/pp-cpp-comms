#pragma once

#include "mesh/l4/media_relay/client/IMediaRelayClient.h"

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <string>
#include <utility>
#include <vector>
#include "live/types/Names.h"

// The relay hops a group's devices meet on, in one process, for the tests of a product's group sessions.

namespace pp::live::live_testing {

class FakeHopClient;

/**
 * The media_relay hops every participant can reach, keyed by hop PeerId: a session per (hop, session
 * id); a frame goes to each other attached member of the sender's session that subscribed (stream,
 * channel) and started its reader — as the Amp coordinator forwards (never back to the sender).
 */
class FakeMediaRelayHop {
public:
  void Attach(const FakeHopClient* client, const std::string& hop_peer_id, const std::string& session_id,
              std::function<void(mesh::MediaDataFrame)> on_frame) {
    std::unique_lock lock(mu_);
    {
      std::lock_guard stats(stats_mu_);
      attached_ever_[client].insert(hop_peer_id);
    }
    Member& m = members_[client];
    m = Member{};
    m.hop_peer_id = hop_peer_id;
    m.session_id = session_id;
    m.on_frame = std::move(on_frame);
  }

  void Detach(const FakeHopClient* client) {
    std::unique_lock lock(mu_); // waits for in-flight deliveries to this member
    members_.erase(client);
  }

  void StartReading(const FakeHopClient* client) {
    std::unique_lock lock(mu_);
    if (auto it = members_.find(client); it != members_.end()) {
      it->second.reading = true;
    }
  }

  mesh::MediaRelayRoe<void> Subscribe(const FakeHopClient* client, uint32_t stream_id, uint16_t channel_id) {
    std::unique_lock lock(mu_);
    auto it = members_.find(client);
    if (it == members_.end()) {
      return mesh::MediaRelayFailure::Of(mesh::MediaRelayErr::Generic, "not attached");
    }
    it->second.subscriptions.insert(SubKey(stream_id, channel_id));
    return {};
  }

  mesh::MediaRelayRoe<void> Unsubscribe(const FakeHopClient* client, uint32_t stream_id, uint16_t channel_id) {
    std::unique_lock lock(mu_);
    if (auto it = members_.find(client); it != members_.end()) {
      it->second.subscriptions.erase(SubKey(stream_id, channel_id));
    }
    return {};
  }

  mesh::MediaRelayRoe<void> Forward(const FakeHopClient* sender, const mesh::MediaDataFrame& frame) {
    std::shared_lock lock(mu_);
    const auto from = members_.find(sender);
    if (from == members_.end()) {
      return mesh::MediaRelayFailure::Of(mesh::MediaRelayErr::NotAttached, "not attached");
    }
    {
      std::lock_guard stats(stats_mu_);
      published_[sender].insert(frame.stream_id);
    }
    for (const auto& [client, member] : members_) {
      if (client == sender || member.hop_peer_id != from->second.hop_peer_id ||
          member.session_id != from->second.session_id || !member.reading ||
          member.subscriptions.count(SubKey(frame.stream_id, frame.channel_id)) == 0) {
        continue;
      }
      member.on_frame(frame);
    }
    return {};
  }

  bool IsAttached(const FakeHopClient* client) const {
    std::shared_lock lock(mu_);
    return members_.count(client) > 0;
  }

  /** True when the client is attached to `session_id` on hop `hop_peer_id`. */
  bool InSession(const FakeHopClient* client, const std::string& hop_peer_id, const std::string& session_id) const {
    std::shared_lock lock(mu_);
    const auto it = members_.find(client);
    return it != members_.end() && it->second.hop_peer_id == hop_peer_id && it->second.session_id == session_id;
  }

  /** True once the client ever attached to `hop_peer_id` (any session). */
  bool EverAttached(const FakeHopClient* client, const std::string& hop_peer_id) const {
    std::lock_guard stats(stats_mu_);
    const auto it = attached_ever_.find(client);
    return it != attached_ever_.end() && it->second.count(hop_peer_id) > 0;
  }

  /** Stream ids this client has published through the hop. */
  std::set<uint32_t> PublishedStreams(const FakeHopClient* client) const {
    std::lock_guard stats(stats_mu_);
    const auto it = published_.find(client);
    return it == published_.end() ? std::set<uint32_t>{} : it->second;
  }

private:
  struct Member {
    std::string hop_peer_id;
    std::string session_id;
    std::function<void(mesh::MediaDataFrame)> on_frame;
    bool reading = false;
    std::set<uint64_t> subscriptions;
  };

  static uint64_t SubKey(uint32_t stream_id, uint16_t channel_id) {
    return (static_cast<uint64_t>(stream_id) << 16) | channel_id;
  }

  mutable std::shared_mutex mu_;
  std::map<const FakeHopClient*, Member> members_;
  mutable std::mutex stats_mu_;
  std::map<const FakeHopClient*, std::set<uint32_t>> published_;
  std::map<const FakeHopClient*, std::set<std::string>> attached_ever_;
};

/** A participant's media_relay client, attached to the shared FakeMediaRelayHop. */
class FakeHopClient final : public mesh::IMediaRelayClient {
public:
  FakeHopClient(FakeMediaRelayHop& hop, std::string local_peer_id)
      : hop_(hop), local_peer_id_(std::move(local_peer_id)) {}

  Roe<std::string> LocalPeerIdBase58() const override { return local_peer_id_; }
  bool IsStarted() const override { return true; }

  mesh::MediaRelayRoe<mesh::MediaRelayQuote> RequestQuote(const std::string& hop_peer_key,
                                                          const mesh::MediaRelayQuoteRequest& /*request*/,
                                                          int /*timeout_ms*/) override {
    std::lock_guard lock(mu_);
    if (unreachable_.count(hop_peer_key) > 0) {
      return mesh::MediaRelayFailure::Of(mesh::MediaRelayErr::Generic, "hop unreachable from " + local_peer_id_);
    }
    ++quote_calls_;
    quoted_hops_.push_back(hop_peer_key);
    mesh::MediaRelayQuote q;
    q.ok = true;
    q.quote_id = local_peer_id_ + "-quote-" + std::to_string(quote_calls_);
    q.a_up_bps = 64000;
    q.pricing_mode = "volunteer";
    return q;
  }

  mesh::MediaRelayRoe<mesh::MediaRelayAttachResult> AcceptAndAttach(const std::string& hop_peer_key,
                                                                    const std::string& /*quote_id*/,
                                                                    const std::string& session_id,
                                                                    const std::string& /*auth_stub*/,
                                                                    std::function<void(mesh::MediaDataFrame)> on_frame,
                                                                    int /*timeout_ms*/) override {
    {
      std::lock_guard lock(mu_);
      if (unreachable_.count(hop_peer_key) > 0) {
        return mesh::MediaRelayFailure::Of(mesh::MediaRelayErr::Generic, "hop unreachable from " + local_peer_id_);
      }
    }
    hop_.Attach(this, hop_peer_key, session_id, std::move(on_frame));
    mesh::MediaRelayAttachResult r;
    r.ok = true;
    r.session_token = "tok-" + local_peer_id_;
    return r;
  }

  void StartClientFrameReader() override { hop_.StartReading(this); }

  mesh::MediaRelayRoe<mesh::MediaRelayAttachResult> AttachAsLocalHop(
      const std::string& /*session_id*/, std::function<void(mesh::MediaDataFrame)> /*on_frame*/) override {
    return mesh::MediaRelayFailure::Of(mesh::MediaRelayErr::Generic, "not a local hop");
  }

  mesh::MediaRelayRoe<void> Subscribe(uint32_t stream_id, uint16_t channel_id) override {
    return hop_.Subscribe(this, stream_id, channel_id);
  }
  mesh::MediaRelayRoe<void> Unsubscribe(uint32_t stream_id, uint16_t channel_id) override {
    return hop_.Unsubscribe(this, stream_id, channel_id);
  }
  mesh::MediaRelayRoe<void> SendFrame(const mesh::MediaDataFrame& frame) override { return hop_.Forward(this, frame); }
  void Detach() override { hop_.Detach(this); }
  bool IsAttached() const override { return hop_.IsAttached(this); }
  bool IsLocalHopAttached() const override { return false; }

  /** This participant cannot reach `hop_peer_id` (quote and attach fail) — e.g. behind a filter. */
  void MakeUnreachable(const std::string& hop_peer_id) {
    std::lock_guard lock(mu_);
    unreachable_.insert(hop_peer_id);
  }

  int QuoteCalls() const {
    std::lock_guard lock(mu_);
    return quote_calls_;
  }
  std::vector<std::string> QuotedHops() const {
    std::lock_guard lock(mu_);
    return quoted_hops_;
  }

private:
  FakeMediaRelayHop& hop_;
  const std::string local_peer_id_;
  mutable std::mutex mu_;
  int quote_calls_ = 0;
  std::vector<std::string> quoted_hops_;
  std::set<std::string> unreachable_;
};

} // namespace pp::live::live_testing
