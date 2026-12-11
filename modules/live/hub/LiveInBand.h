#pragma once

#include "live/LiveSignalCodec.h"
#include "live/hub/ILiveSignals.h"
#include "live/hub/LiveRelayPath.h"
#include "live/hub/LiveRelaySeat.h"
#include "live/hub/LiveSendPort.h"
#include "amp/L1/Clock.h"
#include "common/Module.h"

#include <cstdint>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include "live/types/Names.h"

namespace pp::live {

class LiveSession;

/**
 * What a product without a control lane gives its session to signal inside it (live-products LP002): who this device
 * is, the key it signs with, and the seat and key the session starts on (a link carries them, say).
 */
struct LiveInBandSpec {
  /** This device, as the product names it (its publisher stream is computed from it). */
  LiveParticipantId self;
  /** This device's ML-DSA-65 secret key: every signal it sends in band is signed with it. */
  ByteVector signing_key;
  /** The relay seat the session starts on (no path before it: signals need one, DESIGN § Signals). */
  LiveSeatNotice relay;
  /** The session's key, which every member got with the session. */
  uint32_t key_epoch = 1;
  ByteVector key;
  LiveRole role = LiveRole::PublisherAndSubscriber;
  /** The seat's quote: at most this many participants, and this device's rates. */
  int participants = 8;
  int64_t up_bps = 32'000;
  int64_t down_bps = 64'000;
  /** The device's relay client and dial registry, and the send port onto the client (LiveHost's device). */
  LiveRelaySeat::PortsFn seat_ports;
  std::shared_ptr<LiveSendPort> send;
  const pp::adp::Clock* clock = nullptr;
  /** The frames' AEAD context every member uses (empty: `live-session|<session id>`). */
  std::string frame_context;
};

/**
 * A session's signals inside the session (live-products LP002, DESIGN § Signals inside the session), and the relay
 * seat it takes for a product that has no control lane. Owned by its session; on the owner (`kMediaSessionsOwner`).
 *
 * - **Out:** each signal is numbered for its kind (never lower than the last, and at least the wall clock's seconds, so a
 *   device that restarted goes on above what the others took), signed with this device's key over the session id, and
 *   sent on the reserved data channel; one message per addressee, or one for everyone. A punch and "gave up reaching"
 *   are pair signals: not sent in band (open question 2).
 * - **In:** a message on the reserved channel is read, its sender found by its stream, and taken only when the sender's
 *   admitted identity key verifies it, its number is above the last taken from that sender for its kind, it is for
 *   this device or everyone, and its sender may send it (a seat notice only for its own stream; a refusal only from
 *   the group's owner, which comes with live-products P4: none taken before). Then the session acts on it.
 * - **The seat:** the relay path's host for the session's seat — the session's key, the seat request in its role and
 *   rates, its publisher stream; the path's steps as the seat goes live, is lost and comes back.
 */
class LiveInBand final : public Module, public ILiveSignals, public ILiveRelayPathHost {
public:
  LiveInBand(LiveSession& session, LiveInBandSpec spec);
  LiveInBand(const LiveInBand&) = delete;
  LiveInBand& operator=(const LiveInBand&) = delete;

  const LiveInBandSpec& Spec() const { return spec_; }

  // --- ILiveSignals: out ---------------------------------------------------------------------------
  void Send(const LiveSessionId& session, const std::vector<LiveParticipantId>& to, LiveSignal signal) override;

  // --- In ------------------------------------------------------------------------------------------
  /** A message on the reserved channel from the publisher of `stream_id`. */
  void OnMessage(uint32_t stream_id, std::span<const uint8_t> message);
  /** `who` left (or is re-admitted): the numbers taken from them start over. */
  void Forget(const LiveParticipantId& who);
  /** Signals taken and refused since the start (tests, logs). */
  uint64_t Taken() const { return taken_; }
  uint64_t Refused() const { return refused_; }

  // --- ILiveRelayPathHost: the seat ----------------------------------------------------------------
  Roe<void> LoadKey(LiveSeatAttach& at) override;
  mesh::MediaRelayAttachRequest SeatRequest(const LiveSeatNotice& target) override;
  std::string RelayAddr(const std::string& relay) override;
  bool MayHostSeats() override { return false; }
  int64_t OwnRelayUpBps() override { return 0; }
  uint32_t LocalStream() override;
  void OnSeatAnswered(const LiveSeatAttach& /*at*/, int64_t /*up_bps*/) override {}
  Roe<void> Admits(const LiveSeatAttach& at) override;
  bool HoldsMedia() override { return true; }
  Roe<void> StartEngine(MediaPacketSendFn send) override;
  void StopEngine(const char* why) override;
  bool SessionActive() override { return true; }
  void RefreshAdaptation() override {}
  void OnSeatLive(const LiveSeatAttach& at, bool fresh) override;
  void OnReattaching(int attempt) override;
  void OnReattached() override;
  void OnReattachSlow() override {}
  void InstallCurrentKey() override {}
  Error Failure(LiveErrorCode code) override;

private:
  /** The next number for `kind`: above the last, and at least the wall clock's seconds. */
  uint32_t NextNumber(LiveSignalKind kind);
  void Refuse(const std::string& why);

  LiveSession& session_;
  LiveInBandSpec spec_;
  std::map<LiveSignalKind, uint32_t> last_out_;
  std::map<std::pair<LiveParticipantId, LiveSignalKind>, uint32_t> last_in_;
  uint64_t taken_ = 0;
  uint64_t refused_ = 0;
};

} // namespace pp::live
