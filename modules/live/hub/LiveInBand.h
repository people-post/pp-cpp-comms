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
#include <optional>
#include <set>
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
  /** Its public key (its identity key), sent unsigned before its JoinAsk so that one not told it can check it. */
  ByteVector public_key;
  /**
   * The product's note with this device's JoinAsk (at most kLiveJoinNoteMax bytes; may be empty). Once seated, and
   * when a publisher joins, the device sends its identity key and a JoinAsk: whoever has not admitted it hears it ask
   * (a newcomer asks the members; the members, in turn, ask the newcomer). An admitted member's ask is nothing new.
   */
  ByteVector join_note;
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
 *   rates (asking the relay for the session's publishers), its publisher stream; the path's steps as the seat goes
 *   live, is lost and comes back.
 * - **Joining** (DESIGN § Joining in band): a stream the relay announces that no admitted participant publishes is heard
 *   for its signals alone, from its first message. Its identity key is held only when the stream is the one computed
 *   from the id it names, for an id neither admitted nor refused; its JoinAsk, verified with that key, binds it and
 *   goes up as `live_event::JoinAsked`. The joiner stays out (no seat, no data) until the product admits or refuses it;
 *   a refusal is signed and sent to it, and its id is not heard again in the session. Asking goes both ways: every
 *   device introduces itself when a publisher joins, so a newcomer hears each member it was not told of ask too, and
 *   its product admits them (the link is the capability, LP002) or refuses them. A refusal from one held this way is
 *   read with the key it introduced itself with (`live_event::JoinRefused`).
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

  // --- Joining ---------------------------------------------------------------------------------------------------
  /** The product admits `who`, who asked to join: in the session with the key it asked with, its streams taken. */
  Roe<void> AdmitJoiner(const LiveParticipantId& who);
  /** The product refuses `who` (a held joiner): told, signed (`reason`, for its logs); never heard again here. */
  Roe<void> RefuseJoiner(const LiveParticipantId& who, const std::string& reason);
  /** Joiners whose identity keys are held, not yet admitted or refused (tests, logs). */
  size_t Joiners() const { return joiners_.size(); }
  /**
   * Streams heard and not admitted whose join ask has not come yet: someone is knocking. A product that decides once
   * everyone has asked waits for 0 (with its own deadline: a stream that never asks, a forger's say, counts until
   * the relay says it left).
   */
  size_t Unasked() const;
  /** A joiner held at most (more: the next is refused until one is decided). */
  static constexpr size_t kMaxJoiners = 64;
  /** Signals taken and refused since the start (tests, logs). */
  uint64_t Taken() const { return taken_; }
  uint64_t Refused() const { return refused_; }

  // --- ILiveRelayPathHost: the seat ----------------------------------------------------------------
  Roe<void> LoadKey(LiveSeatAttach& at) override;
  std::optional<LiveRelaySeatRequest> SeatAsk(const LiveSeatNotice& target) override;
  std::string RelayAddr(const std::string& relay) override;
  /** A link that names this device's relay seats it there (the only way to take that seat). */
  bool MayHostSeats() override { return true; }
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
  void OnPublisher(uint32_t stream_id, bool joined) override;

  /** The introduction `AskSoon` asked for: this device's identity key and its JoinAsk, sent once. */
  void RunAsk();

private:
  /** One not admitted who asks to be, heard on its stream: its identity key, and whether its JoinAsk came. */
  struct Joiner {
    LiveParticipantId id;
    ByteVector key;
    bool asked = false;
    uint32_t last_ask = 0;
    bool refused_us = false;
  };
  /** `body` for `to` (empty: everyone), numbered, signed and sent; false: not sent (logged). */
  bool SendSigned(const LiveParticipantId& to, const LiveInBandBody& body);
  /** This device's identity key and JoinAsk, sent once the session runs its work next: the publisher events already
   * queued (a reattach announces the whole set) come first, so they cost one introduction. */
  void AskSoon();
  void OnIdentityKey(uint32_t stream_id, std::span<const uint8_t> message);
  void OnJoinerMessage(uint32_t stream_id, std::span<const uint8_t> message);
  /** Stop hearing a stream heard for its signals alone (`admitted`: it is taken whole now, its subscription kept). */
  void StopHearing(uint32_t stream_id, bool admitted = false);
  /** The next number for `kind`: above the last, and at least the wall clock's seconds. */
  uint32_t NextNumber(LiveSignalKind kind);
  void Refuse(const std::string& why);

  LiveSession& session_;
  LiveInBandSpec spec_;
  std::map<LiveSignalKind, uint32_t> last_out_;
  std::map<std::pair<LiveParticipantId, LiveSignalKind>, uint32_t> last_in_;
  uint64_t taken_ = 0;
  uint64_t refused_ = 0;
  /** Streams heard for their signals alone (announced, no admitted participant's), and the signed messages that came
   * before their sender's identity key (at most kMaxEarly a stream, the latest). */
  std::set<uint32_t> heard_;
  std::map<uint32_t, std::vector<std::vector<uint8_t>>> early_;
  static constexpr size_t kMaxEarly = 4;
  std::map<uint32_t, Joiner> joiners_; // by stream
  std::set<LiveParticipantId> refused_ids_;
  bool ask_due_ = false;
};

} // namespace pp::live
