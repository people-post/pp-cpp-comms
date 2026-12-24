#pragma once

#include "common/Error.h"
#include "common/Module.h"
#include "live/hub/LiveReachSignaling.h"
#include "calls/CallTypes.h"
#include "calls/hub/CallControlClient.h"

#include <functional>
#include <optional>
#include <utility>
#include <string>
#include <vector>
#include "calls/types/Names.h"

namespace pp::calls {

/**
 * Call-control as the carrier of live's reach signals to the active call's peer (calls-through-live CT004): the
 * signalled punch (H012) and the relay hint (H011, calls' wire: the circuit R1), which live's `LiveReachSignaling`
 * makes and reads; and our caps after a mobility change (K005), calls' own. Inbound ones for a call that is not the
 * active one are ignored. Owned by CallSessionManager. Calls owner.
 */
class CallReachSignals : public Module, public ILiveReachCarrier {
public:
  /** The call session side (CallDevice binds). */
  struct CallPorts {
    std::function<std::optional<std::string>()> active_call_id;
    /**
     * The participant `call_id`'s pair is with — who the pair's signals go to (live-sessions S5c: addressed by
     * participant; calls: the one other participant of the call's live session).
     */
    std::function<std::optional<std::string>(const std::string& call_id)> pair_participant;
    std::function<std::string()> local_identity;
    std::function<std::optional<CallPeerCaps>()> local_caps;
    std::function<std::vector<std::string>()> local_listen_addrs;
    std::function<std::string()> local_peer_id;
    /** Privacy: answer a signalling punch only from peers this allows (unset = all). */
    std::function<bool(const std::string& peer)> may_learn_our_address;
    std::function<void(const std::string& key, const std::vector<std::string>& addrs)> register_listen;
    /** A participant's caps changed mid-call. */
    std::function<void(const std::string& call_id, const std::string& identity, const CallPeerCaps& caps)> on_peer_caps;
  };
  /** The network side (the call stack binds): live's network ports for its reach signals. */
  using MeshPorts = LiveReachSignaling::NetworkPorts;

  explicit CallReachSignals(CallControlClient& control);

  void SetCallPorts(CallPorts ports);
  void SetMeshPorts(MeshPorts ports);

  /** H011: tell the active call's pair participant our R1 (kept until there is one). */
  void AnnounceCircuitR1(const std::string& r1) { signals_.AnnounceRelay(r1); }
  void FlushCircuitR1() { signals_.FlushRelayHint(); }
  /** H012: exchange punch candidates with the active call's pair participant. */
  void RequestSignalingPunch(const std::string& target_peer_id, const std::vector<std::string>& my_addrs,
                             std::function<void(Roe<void>)> done) {
    signals_.RequestPunch(target_peer_id, my_addrs, std::move(done));
  }
  /** K005: our caps changed mid-call — tell the active call's pair participant. */
  void AnnounceCapsUpdate();

  Roe<void> HandleInboundCircuitR1(const std::string& detail_json);
  Roe<void> HandleInboundCapsUpdate(const std::string& detail_json, const std::string& sender_identity);
  Roe<void> HandleInboundPunchOffer(const std::string& detail_json, const std::string& sender_identity);
  Roe<void> HandleInboundPunchAnswer(const std::string& detail_json);

  // --- ILiveReachCarrier: live's signals on calls' wire ------------------------------------------------------------
  std::optional<LiveSessionId> ActiveSession() const override;
  Roe<void> SendPunch(bool offer, const LivePunchSignal& signal) override;
  bool SendRelayHint(const LiveRelayHint& hint) override;

private:
  /** The active call and the participant its pair is with; nullopt when there is none. */
  std::optional<std::pair<std::string, std::string>> ActivePairParticipant() const;
  bool IsActiveCall(const std::string& call_id) const;

  CallControlClient& control_;
  CallPorts call_;
  LiveReachSignaling signals_{*this};
};

} // namespace pp::calls
