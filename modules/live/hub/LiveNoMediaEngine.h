#pragma once

#include "media/types/IMediaSessionEngine.h"

#include <mutex>
#include <string>
#include "live/types/Names.h"

namespace pp::live {

/**
 * The engine of a session that carries no audio or video (live-products LP001): a product whose sessions are data only
 * builds no media engine, and its host lends its sessions this one. It "runs" a session as the paths start and stop it
 * (so a seat's commit and a pair's connect go as they do with media), captures nothing, plays nothing and drops what
 * reaches it. The data track never goes through an engine (TC009). Any thread.
 */
class LiveNoMediaEngine final : public IMediaSessionEngine {
public:
  Roe<void> StartDuplex(const std::string& session_id, MediaPacketSendFn send) override;
  void Stop() override;
  bool IsActive() const override;
  bool IsPacketMode() const override { return IsActive(); }
  std::string ActiveSessionId() const override;
  int64_t StartedAtMs() const override;
  void OnInboundPacket(const MediaPacket& /*packet*/) override {}
  void ReleaseRemoteStream(uint32_t /*stream_id*/) override {}
  void NoteOutboundDrop() override {}
  void NoteUplinkBudget(int64_t /*per_user_up_bps*/) override {}
  void ApplyTargets(const MediaTargets& /*targets*/) override {}
  void SetMuted(bool muted) override;
  bool IsMuted() const override;
  Roe<void> SetCameraEnabled(bool enabled, int display_rotation_degrees) override;
  bool IsCameraEnabled() const override { return false; }
  bool HasLocalCapture() const override { return false; }
  void RequestVideoKeyframe() override {}
  double PathPressure() const override { return 0.0; }
  MediaEngineHealth HealthSnapshot() const override;

private:
  mutable std::mutex mu_;
  std::string running_;
  int64_t started_at_ms_ = 0;
  bool muted_ = false;
};

} // namespace pp::live
