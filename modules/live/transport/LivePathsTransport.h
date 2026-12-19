#pragma once

#include "amp/L1/Clock.h"
#include "amp/link/AmpGuest.h"
#include "live/transport/LivePairLegs.h"
#include "live/types/ILiveTransport.h"
#include "mesh/live/LivePaths.h"

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include "live/types/Names.h"

namespace pp::live {

/**
 * The 1:1 call-media transport on the mesh's live paths: the device's legs (LivePairLegs) behind ILiveTransport, with
 * the call the device shows (the active leg). Prefer ConnectAsync — the mesh's driver drives Amp; sync Connect is for
 * tests/harnesses.
 */
class LivePathsTransport : public ILiveTransport {
public:
  /**
   * The call's protocol on the mesh's live paths (the mesh names none since v12): `/pp/realtime/1.0.0`
   * (kLivePairProtocolId), its control and media by class — CallMediaControlChannelPolicy, CallMediaChannelPolicy — as
   * released peers open and serve them. What `mesh::LivePaths::Options::protocol` is given.
   */
  static mesh::LivePathProtocol Protocol();

  /**
   * On `paths` and `lane` (LivePairLegs): the product's from the mesh's connectivity (`mesh::LivePaths::Create` with
   * Protocol()) and `MeshHost::AmpGuest()`; `timer_clock` the legs' timers — MonotonicClock::Process() in the product.
   */
  LivePathsTransport(std::shared_ptr<mesh::LivePaths> paths, pp::amp::AmpGuest lane, const pp::adp::Clock& timer_clock);
  ~LivePathsTransport() override;

  LivePathsTransport(const LivePathsTransport&) = delete;
  LivePathsTransport& operator=(const LivePathsTransport&) = delete;

  void Start() override;
  void Stop() override;

  void SetInboundHandler(LiveInboundHandler handler) override;
  void ClearInboundHandler() override;

  bool IsActive() const override;
  LivePairConnectParams ActiveParams() const override;
  LivePairSessionPhase Phase() const override;
  LiveLinkKind ActiveLinkKind() const override;
  std::string ActiveRemotePeerId() const override;
  LiveLinkCounters ActiveLinkCounters() const override;
  void MigrateTo(LiveLinkKind kind, std::function<void(Roe<void>)> done) override;
  LiveLinkKind StandbyLinkKind() const override;
  void SetAutoMigrateToDirect(bool allow) override;
  void AddStandby(LiveLinkKind kind, std::function<void(Roe<void>)> done) override;
  void Detach(const std::string& session_id) override;
  void DetachUnlessActive(const std::string& session_id) override;
  void DetachAll() override;
  void HangUp(const std::string& session_id) override;

  void ConnectAsync(const LivePairConnectParams& params, LivePairCallbacks callbacks,
                    std::function<void(LiveTransportRoe)> on_done, int timeout_ms = 15000) override;

  LiveTransportRoe Connect(const LivePairConnectParams& params, LivePairCallbacks callbacks,
                           int timeout_ms = 15000) override;

  Roe<void> SendAudio(const std::vector<uint8_t>& opus_payload, uint32_t seq, uint8_t mark = 0) override;
  Roe<void> SendMedia(uint8_t channel, const std::vector<uint8_t>& payload, uint32_t seq, uint8_t mark = 0,
                      uint64_t instance = 0, uint32_t capture_ts = 0) override;
  Roe<void> SendNote(const std::string& session_id, const std::vector<uint8_t>& note) override;
  Roe<void> SendData(uint8_t channel, uint16_t lifetime_ms, const std::vector<uint8_t>& message) override;
  Roe<void> AskData(uint8_t channel, const std::vector<uint32_t>& seqs) override;
  void StepData() override;
  std::optional<int64_t> DataDueInMs() const override;

  LivePairLegs& Legs() { return legs_; }

private:
  LiveLinkId ActiveLinkId() const;
  /** `session_id` is gone: drop the leg it left, unless the transport already serves another call. */
  void ForgetSession(const std::string& session_id);

  LivePairLegs legs_;
  mutable std::mutex mu_;
  LiveLinkId active_leg_{};
  LivePairConnectParams active_params_;
  std::atomic<bool> started_{false};
  /** Answers may arrive after this transport is gone (they are posted); they skip its state then. */
  std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);
};

} // namespace pp::live
