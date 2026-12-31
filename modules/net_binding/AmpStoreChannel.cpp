#include "net_binding/AmpStoreChannel.h"

#include "core/error/AppError.h"
#include "net_binding/AmpLane.h"
#include "amp/L3/ChannelPolicy.h"
#include "core/net/RelayLink.h"

#include <condition_variable>
#include <deque>
#include <future>
#include <mutex>
#include <utility>
#include <vector>
#include "net_binding/types/Names.h"

namespace pp::net_binding {

namespace {

using ::pp::core::IStoreChannel;
using ::pp::core::StoreChannelOpened;

/** Runs `task` on the io lane of the node `port` opens on; false when the node is gone. */
bool PostToIo(const std::weak_ptr<PeerPort>& port, std::function<void()> task) {
  auto live = port.lock();
  std::optional<pp::amp::AmpGuest> guest = live ? live->Guest() : std::nullopt;
  if (!guest) {
    return false;
  }
  guest->PostToIo(std::move(task));
  return true;
}

/** What the lane and the transfer's worker share: the frames that arrived, and whether the channel ended. */
struct ChannelState {
  std::mutex mu;
  std::condition_variable arrived;
  std::deque<std::vector<uint8_t>> frames; // mu
  bool ended = false;                      // mu
  std::string end_reason;                  // mu
  /** The open's waiter gave up: a channel that opens after is closed at once. */
  bool abandoned = false; // mu
  /** Set by the open's answer under `mu`; used on the io lane only after that. */
  std::shared_ptr<pp::amp::ChannelSession> session;

  void End(std::string why) {
    {
      std::lock_guard lock(mu);
      if (ended) {
        return;
      }
      ended = true;
      end_reason = std::move(why);
    }
    arrived.notify_all();
  }
};

class AmpStoreChannel final : public IStoreChannel {
public:
  AmpStoreChannel(std::weak_ptr<PeerPort> port, std::shared_ptr<ChannelState> state)
      : port_(std::move(port)), state_(std::move(state)) {}
  ~AmpStoreChannel() override { Close(); }

  Roe<void> Send(std::span<const uint8_t> message) override {
    {
      std::lock_guard lock(state_->mu);
      if (state_->ended) {
        return AppError::Network(Err::Network::Unreachable, "relay store channel: closed (" + state_->end_reason + ")");
      }
    }
    std::shared_ptr<ChannelState> state = state_;
    const bool posted =
        PostToIo(port_, [state, bytes = std::vector<uint8_t>(message.begin(), message.end())]() mutable {
          if (!state->session || state->session->IsClosed()) {
            state->End("closed before a send");
            return;
          }
          if (auto sent = state->session->Send(std::move(bytes)); !sent) {
            state->End("a send failed: " + sent.error().message);
          }
        });
    if (!posted) {
      state_->End("the mesh is down");
      return AppError::Network(Err::Network::Unreachable, "relay store channel: the mesh is down");
    }
    return {};
  }

  Roe<std::vector<uint8_t>> Receive(const std::chrono::milliseconds timeout) override {
    std::unique_lock lock(state_->mu);
    if (!state_->arrived.wait_for(lock, timeout, [&] { return !state_->frames.empty() || state_->ended; })) {
      return AppError::Network(Err::Network::Timeout, "relay store channel: no message in time");
    }
    if (!state_->frames.empty()) {
      std::vector<uint8_t> frame = std::move(state_->frames.front());
      state_->frames.pop_front();
      return frame;
    }
    return AppError::Network(Err::Network::Unreachable, "relay store channel: ended (" + state_->end_reason + ")");
  }

  void Close() override {
    if (closed_.exchange(true)) {
      return;
    }
    state_->End("closed");
    std::shared_ptr<ChannelState> state = state_;
    (void)PostToIo(port_, [state]() {
      if (state->session && !state->session->IsClosed()) {
        state->session->Close();
      }
      state->session.reset();
    });
  }

private:
  std::weak_ptr<PeerPort> port_;
  std::shared_ptr<ChannelState> state_;
  std::atomic<bool> closed_{false};
};

} // namespace

pp::amp::ChannelPolicy RelayStoreChannelPolicy() {
  pp::amp::ChannelPolicy policy = pp::amp::BulkChannelPolicy();
  policy.traffic = AmpTrafficClassOf(kStoreChannelLane);
  return policy;
}

AmpStoreChannelOpener::AmpStoreChannelOpener(std::shared_ptr<PeerPort> port, std::string relay_peer_id,
                                             std::vector<std::string> hints,
                                             const std::chrono::milliseconds open_within)
    : port_(std::move(port)),
      relay_peer_id_(std::move(relay_peer_id)),
      hints_(RelayDialHints(relay_peer_id_, hints)),
      open_within_(open_within) {}

Roe<StoreChannelOpened> AmpStoreChannelOpener::Open() {
  if (!port_ || relay_peer_id_.empty()) {
    return AppError::Network(Err::Network::Unreachable, "relay store: no port or no PeerId");
  }
  // The relay's addresses, once: a port's open by its PeerId dials them (as AmpRelayTransport registers its own).
  std::call_once(hints_registered_, [this] {
    if (std::optional<pp::amp::AmpGuest> guest = port_->Guest(); guest && !hints_.empty()) {
      (void)guest->RegisterEndpoints(relay_peer_id_, hints_);
    }
  });
  auto state = std::make_shared<ChannelState>();
  pp::amp::PortHandlers handlers;
  handlers.on_frame = [state](Roe<std::vector<uint8_t>> frame) {
    if (!frame) {
      state->End("a message was not read: " + frame.error().message);
      return false;
    }
    {
      std::lock_guard lock(state->mu);
      state->frames.push_back(std::move(frame.value()));
    }
    state->arrived.notify_all();
    return true;
  };
  handlers.on_closed = [state](const pp::amp::ChannelEnd& end) { state->End(std::string(end.text)); };

  /** The open's outcome: a channel, relayed, or the open's failure. */
  struct Opened {
    bool ok = false;
    bool relayed = false;
    std::string why;
  };
  auto promise = std::make_shared<std::promise<Opened>>();
  std::future<Opened> opened = promise->get_future();
  port_->Open(relay_peer_id_, PeerReach::Service, open_within_, std::move(handlers),
              [state, promise](mesh::MeshPortOpenRoe result) {
                if (!result) {
                  promise->set_value(Opened{.why = result.error().message});
                  return;
                }
                std::shared_ptr<pp::amp::ChannelSession> session = result.value().channel.session;
                if (!session) {
                  promise->set_value(Opened{.why = "the port answered no channel"});
                  return;
                }
                if (result.value().kind == mesh::PeerLinkKind::Relayed) {
                  session->Close();
                  promise->set_value(Opened{.relayed = true});
                  return;
                }
                {
                  std::lock_guard lock(state->mu);
                  if (state->abandoned) {
                    session->Close();
                    return;
                  }
                  state->session = std::move(session);
                }
                promise->set_value(Opened{.ok = true});
              });
  // The open answers within `open_within_`; a margin for the lane's turn.
  if (opened.wait_for(open_within_ + std::chrono::seconds(2)) != std::future_status::ready) {
    std::shared_ptr<pp::amp::ChannelSession> late;
    {
      std::lock_guard lock(state->mu);
      state->abandoned = true;
      late = std::exchange(state->session, nullptr);
    }
    if (late) {
      (void)PostToIo(port_, [late]() { late->Close(); });
    }
    return AppError::Network(Err::Network::Timeout, "relay store: the channel did not open in time");
  }
  const Opened outcome = opened.get();
  if (outcome.relayed) {
    return StoreChannelOpened{.relayed = true};
  }
  if (!outcome.ok) {
    return AppError::Network(Err::Network::Unreachable, "relay store: the channel did not open: " + outcome.why);
  }
  return StoreChannelOpened{.channel = std::make_unique<AmpStoreChannel>(port_, std::move(state))};
}

} // namespace pp::net_binding
