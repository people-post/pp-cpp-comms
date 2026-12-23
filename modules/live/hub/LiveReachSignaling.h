#pragma once

#include "live/LiveReachSignals.h"
#include "live/LiveIds.h"

#include "common/Error.h"
#include "common/Module.h"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include "live/types/Names.h"

namespace pp::live {

/**
 * What the product carries of live's reach signals (calls-through-live CT004): to the pair participant of its active
 * session, over its own signalling, encoded as its signalling does. It reads nothing in them.
 */
class ILiveReachCarrier {
public:
  virtual ~ILiveReachCarrier() = default;
  /** The session the signals are for now (none: nobody to send to). */
  virtual std::optional<LiveSessionId> ActiveSession() const = 0;
  /** Send a punch offer (`offer`) or answer to the active session's pair participant. */
  virtual Roe<void> SendPunch(bool offer, const LivePunchSignal& signal) = 0;
  /** Send our relay hint; false: nobody to send it to yet (live keeps it for the next flush). */
  virtual bool SendRelayHint(const LiveRelayHint& hint) = 0;
};

/**
 * Live's reach signals for a session's pair (calls-through-live CT004): the signalled punch (H012) and the relay hint
 * (H011). Live makes and reads them; its carrier sends them, and hands back the ones its peer sent. One per device's
 * product; on the product's owner thread, as its carrier.
 */
class LiveReachSignaling : public Module {
public:
  /** What the network binding lends: the punch burst, our punch candidates, the late reserve's preference. */
  struct NetworkPorts {
    std::function<void(const std::vector<std::string>& peer_addrs, int window_ms, std::function<void(Roe<void>)> done)>
        punch_burst;
    std::function<std::vector<std::string>()> local_punch_addrs;
    std::function<void(const std::string& relay)> prefer_late_reserve;
  };
  /** What this device lends: its listen addresses and id, whom it may tell its address, where it listens for a peer. */
  struct DevicePorts {
    std::function<std::vector<std::string>()> local_listen_addrs;
    std::function<std::string()> local_peer_id;
    /** Privacy: answer a signalled punch only from senders this allows (unset: all). */
    std::function<bool(const std::string& sender)> may_learn_our_address;
    std::function<void(const std::string& key, const std::vector<std::string>& addrs)> register_listen;
  };

  /** `carrier` outlives this. */
  explicit LiveReachSignaling(ILiveReachCarrier& carrier);
  ~LiveReachSignaling() override;
  LiveReachSignaling(const LiveReachSignaling&) = delete;
  LiveReachSignaling& operator=(const LiveReachSignaling&) = delete;

  /** Either side may be (re)bound later: the exchange reads them at use. */
  void SetNetworkPorts(NetworkPorts ports) { network_ = std::move(ports); }
  void SetDevicePorts(DevicePorts ports) { device_ = std::move(ports); }

  /** H011: tell the active session's pair participant the relay our reach chose (kept until there is one). */
  void AnnounceRelay(const std::string& relay);
  /** H011: send a kept relay hint now that there may be someone to send it to. */
  void FlushRelayHint();
  /** H012: exchange punch candidates with the active session's pair participant; `done` once the burst ends. */
  void RequestPunch(const std::string& target_peer_id, const std::vector<std::string>& my_addrs,
                    std::function<void(Roe<void>)> done);

  /** The peer's punch offer, as its carrier received it from `sender` (authenticated by the carrier). */
  Roe<void> OnPunchOffer(const LivePunchSignal& offer, const std::string& sender);
  /** The peer's punch answer. */
  Roe<void> OnPunchAnswer(const LivePunchSignal& answer);
  /** The peer's relay hint: our late reserve prefers it. */
  void OnRelayHint(const LiveRelayHint& hint);

private:
  void BindExchangePorts();

  /** The mesh's exchange and hint, which live drives (kept out of this header: CT002). */
  struct Mesh;

  ILiveReachCarrier& carrier_;
  NetworkPorts network_;
  DevicePorts device_;
  std::unique_ptr<Mesh> mesh_;
};

} // namespace pp::live
