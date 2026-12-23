#pragma once

#include "live/hub/LiveRelayPath.h"
#include "media/types/IMediaSessionEngine.h"

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include "live/types/Names.h"

namespace pp::live::live_testing {

/**
 * A product's side of a relay path as a test writes it (ILiveRelayPathHost): a key for each attach, its seat in live's
 * words, admission as set, the engine started on the fake port; the engine's starts counted.
 */
class FakeRelayPathHost final : public ILiveRelayPathHost {
public:
  FakeRelayPathHost(std::string session, IMediaSessionEngine& engine) : session_(std::move(session)), engine_(engine) {}

  Roe<void> LoadKey(LiveSeatAttach& at) override {
    if (!has_key) {
      return Error("no key");
    }
    at.epoch = 1;
    at.key = ByteVector(32, 0x11);
    return {};
  }
  /** In live's words: the path makes the mesh's request of it. */
  LiveRelaySeatRequest SeatAsk(const LiveSeatNotice& /*target*/) override {
    return MakeLiveRelaySeatRequest(LiveRole::PublisherAndSubscriber, session_, 3, 32'000, 64'000);
  }
  std::string RelayAddr(const std::string& /*relay*/) override { return {}; }
  bool MayHostSeats() override { return false; }
  int64_t OwnRelayUpBps() override { return 0; }
  uint32_t LocalStream() override { return 7; }
  void OnSeatAnswered(const LiveSeatAttach& /*at*/, int64_t /*up_bps*/) override {}
  Roe<void> Admits(const LiveSeatAttach& /*at*/) override { return admits ? Roe<void>() : Roe<void>(Error("no")); }
  bool HoldsMedia() override { return true; }
  Roe<void> StartEngine(MediaPacketSendFn send) override {
    ++engine_starts;
    return engine_.StartDuplex(session_, std::move(send));
  }
  void StopEngine(const char* /*why*/) override { engine_.Stop(); }
  bool SessionActive() override { return true; }
  void RefreshAdaptation() override {}
  void OnSeatLive(const LiveSeatAttach& /*at*/, bool /*fresh*/) override {}
  void OnReattaching(int /*attempt*/) override {}
  void OnReattached() override {}
  void OnReattachSlow() override {}
  void InstallCurrentKey() override {}
  Error Failure(LiveErrorCode code) override { return Error(LiveErrorCodeName(code)); }

  bool admits = true;
  bool has_key = true;
  int engine_starts = 0;

private:
  const std::string session_;
  IMediaSessionEngine& engine_;
};

} // namespace pp::live::live_testing
