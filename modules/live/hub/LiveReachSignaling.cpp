#include "live/hub/LiveReachSignaling.h"

#include "live/hub/LiveConnectDiag.h"
#include "live/hub/LiveMeshValues.h"
#include "mesh/reach/CircuitR1Hint.h"
#include "mesh/reach/SignalingPunchExchange.h"

#include "common/LogText.h"

#include <chrono>
#include <memory>
#include <utility>
#include "live/types/Names.h"

namespace pp::live {

struct LiveReachSignaling::Mesh {
  mesh::SignalingPunchExchange punch;
  mesh::CircuitR1Hint hint;
};

LiveReachSignaling::LiveReachSignaling(ILiveReachCarrier& carrier)
    : carrier_(carrier), mesh_(std::make_unique<Mesh>()) {
  redirectLogger("LiveReachSignaling");
  BindExchangePorts();
}

LiveReachSignaling::~LiveReachSignaling() = default;

void LiveReachSignaling::AnnounceRelay(const std::string& relay) {
  mesh_->hint.Announce(relay);
}

void LiveReachSignaling::FlushRelayHint() {
  mesh_->hint.Flush();
}

void LiveReachSignaling::RequestPunch(const std::string& target_peer_id, const std::vector<std::string>& my_addrs,
                                      std::function<void(Roe<void>)> done) {
  mesh_->punch.Request(target_peer_id, my_addrs, std::move(done));
}

void LiveReachSignaling::OnRelayHint(const LiveRelayHint& hint) {
  mesh_->hint.OnInbound(hint.relay);
}

void LiveReachSignaling::BindExchangePorts() {
  mesh::SignalingPunchExchange::Ports punch;
  const auto send = [this](const bool offer, const mesh::PunchSignal& signal) -> Roe<void> {
    if (auto sent = carrier_.SendPunch(offer, LivePunchSignalOf(signal)); !sent) {
      return sent;
    }
    if (const auto session = carrier_.ActiveSession();
        session && LiveDiagBudget::Shared().Allow(*session, LiveDiagEvent::Punch)) {
      LivePunchLine(offer ? logging::ShareWord("offer_out") : logging::ShareWord("answer_out"), *session,
                    signal.window_ms, signal.addrs.size(), 0)
          .Emit();
    }
    return {};
  };
  punch.send_offer = [send](const mesh::PunchSignal& offer) { return send(true, offer); };
  punch.send_answer = [send](const mesh::PunchSignal& answer) { return send(false, answer); };
  punch.burst = [this](const std::vector<std::string>& addrs, int window_ms,
                       mesh::SignalingPunchExchange::DoneFn done) {
    if (!network_.punch_burst) {
      done(Error("signaling punch burst unavailable"));
      return;
    }
    // The result may come from another thread; the line needs only the session, the window and the clock.
    const auto session = carrier_.ActiveSession();
    if (!session || !LiveDiagBudget::Shared().Allow(*session, LiveDiagEvent::Punch)) {
      network_.punch_burst(addrs, window_ms, std::move(done));
      return;
    }
    LivePunchLine("burst_start", *session, window_ms, addrs.size(), 0).Emit();
    network_.punch_burst(
        addrs, window_ms,
        [session = *session, window_ms, count = addrs.size(), started = std::chrono::steady_clock::now(),
         done = std::move(done)](Roe<void> result) {
          const auto ms =
              std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
          if (LiveDiagBudget::Shared().Allow(session, LiveDiagEvent::Punch)) {
            LivePunchLine(result ? logging::ShareWord("burst_ok") : logging::ShareWord("burst_fail"), session,
                          window_ms, count, ms)
                .Emit();
          }
          done(std::move(result));
        });
  };
  punch.register_listen = [this](const std::string& key, const std::vector<std::string>& addrs) {
    if (device_.register_listen) {
      device_.register_listen(key, addrs);
    }
  };
  punch.local_candidates = [this]() {
    std::vector<std::string> addrs =
        network_.local_punch_addrs ? network_.local_punch_addrs() : std::vector<std::string>{};
    if (addrs.empty() && device_.local_listen_addrs) {
      addrs = device_.local_listen_addrs();
    }
    return addrs;
  };
  punch.local_peer_id = [this]() { return device_.local_peer_id ? device_.local_peer_id() : std::string{}; };
  // The authenticated signalling sender only: the offer's peer_id is self-declared.
  punch.may_answer = [this](const std::string& sender_key) {
    return !device_.may_learn_our_address || device_.may_learn_our_address(sender_key);
  };
  mesh_->punch.SetPorts(std::move(punch));

  mesh::CircuitR1Hint::Ports hint;
  hint.send = [this](const std::string& relay) {
    if (!carrier_.SendRelayHint(LiveRelayHint{relay})) {
      log().debug << "relay hint pending (no pair participant to tell) relay=" << relay;
      return false;
    }
    if (const auto session = carrier_.ActiveSession();
        session && LiveDiagBudget::Shared().Allow(*session, LiveDiagEvent::Relay)) {
      LiveRelayLine("out", *session, relay).Emit();
    }
    return true;
  };
  hint.prefer_late_reserve = [this](const std::string& relay) {
    if (network_.prefer_late_reserve) {
      network_.prefer_late_reserve(relay);
    }
  };
  mesh_->hint.SetPorts(std::move(hint));
}

Roe<void> LiveReachSignaling::OnPunchOffer(const LivePunchSignal& offer, const std::string& sender) {
  return mesh_->punch.OnOffer(MeshPunchSignal(offer), sender);
}

Roe<void> LiveReachSignaling::OnPunchAnswer(const LivePunchSignal& answer) {
  return mesh_->punch.OnAnswer(MeshPunchSignal(answer));
}

} // namespace pp::live
