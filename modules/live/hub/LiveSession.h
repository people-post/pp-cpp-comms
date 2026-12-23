#pragma once

#include "media/types/IMediaSessionEngine.h"
#include "live/types/LiveClock.h"
#include "media/types/MediaPacket.h"
#include "live/hub/ILivePolicy.h"
#include "live/hub/LiveDataPlane.h"
#include "live/hub/LiveEngineHandle.h"
#include "live/hub/LiveEvents.h"
#include "live/hub/LiveFrameChannel.h"
#include "live/hub/LiveInBand.h"
#include "live/hub/LivePairPath.h"
#include "live/hub/LiveParticipant.h"
#include "live/LiveSessionPath.h"
#include "live/hub/LiveRelayPath.h"
#include "live/hub/LiveRelaySeat.h"
#include "live/hub/LiveSendPort.h"
#include "live/LivePathKind.h"
#include "live/ParticipantLiveness.h"
#include "live/hub/LiveLivenessStep.h"
#include "live/LiveKeyRing.h"
#include "live/LiveMediaClaim.h"

#include "common/Error.h"
#include "common/runtime/OwnerOutbox.h"

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <variant>
#include <vector>
#include "live/types/Names.h"

namespace pp::live {

/**
 * What a product lends a session's relay path when it opens it (live-sessions S5c): the product's words and wires the
 * session cannot spell — its frame context, the relay's send port and attach ports (the device's relay client), its
 * signals — and its clock. Each outlives the path (the product closes the path before it lets go of them).
 */
struct LiveRelayPathSpec {
  /** The product's AEAD context for every frame (calls: CallMediaSfuContext(call id)). */
  std::string frame_context;
  /** Where frames go now (null: nowhere yet; `FrameChannel()->SetSendPort` swaps it). */
  std::shared_ptr<LiveSendPort> send;
  /** The device's relay client and dial registry, read at each attach. */
  LiveRelaySeat::PortsFn seat_ports;
  ILiveSignals* signals = nullptr;
  const LiveClock* clock = nullptr;
};

/** What a product lends a session's pair path when it opens it: the device's transport and what the pair reaches through. */
struct LivePairPathSpec {
  ILiveTransport* transport = nullptr;
  LivePairReachDeps reach;
  /** Times the pair's short waits (`LivePairPath`'s constructor). */
  const LiveClock* wait_clock = nullptr;
};

/**
 * One live session (live-sessions LS001, DESIGN § Components): what a session is while it lives, whichever product
 * holds it — today calls' CallMedia, one per admission of a call. Its
 * state has one writer, the owner (`kMediaSessionsOwner`, LS002): the products' runners host it; it never posts,
 * schedules or waits (LS006).
 *
 * - **The engine.** It is the only object that starts, re-points and stops the media engine for the session (V057);
 *   its legs get the handle (`Engine()`): whether the engine runs this session and for which leg, and the data plane.
 * - **The keys.** One epoch key ring (`Keys()`, V003 / V068), created with the session and outliving every leg and
 *   seat (DESIGN § Threads rule 3): a reattach or a move to another relay changes the seat, never the ring. The product
 *   mints and sends keys (settled question 1); the ring holds them and V068's hold. The ring is thread-safe: the data
 *   threads seal and open with it.
 * - **The participants** (LS007): one `LiveParticipant` per remote participant the product admits (`Admit`, `Remove`:
 *   calls' workflow on each roster change), its stream id computed once and its V067 clock held; the paths read who is
 *   in the session here, never the product's roster.
 * - **The participants' liveness.** The session's watch over their clocks (V067: `Liveness()`, the checks of the
 *   session as a whole), on the windows the product's policy gives for the session (`ILivePolicy::Liveness`).
 * - **The product's policy** (`Policy()`, live-sessions S4): what the session may do, asked at each choice (DESIGN §
 *   Ports); the product's object, lent for the session's life.
 * - **Its events** (`Outbox()`): what its paths find — who left, who is quiet, cut off, taken as gone, a give-up with
 *   its `LiveErrorCode` — go up as `LiveEvent`s through the outbox the product gives the session, never as a path's
 *   return value (DESIGN § The surface).
 *
 * - **Its paths** (S5c): the relay path with its seat and frame channel, and the pair path, each held here for as long as
 *   the product keeps it open (`OpenRelayPath`, `OpenPairPath`: the product lends what only it can name, and closes
 *   the path before it lets go of that). The product's paths command them through the session (`TakeSeat`,
 *   `ConnectPair`) and read them (`RelayPath()`, `PairPath()`); the device's media claim (`SetMediaClaim`) is what
 *   the engine's start for a path holds.
 */
class LiveSession : private ILiveParticipantsOwner {
public:
  /**
   * `engine` outlives the session (the one who builds the engine keeps both); so does `policy`, the product's, which
   * gives the participants' liveness windows here and answers the session's choices later.
   */
  LiveSession(std::string session_id, IMediaSessionEngine& engine, const ILivePolicy& policy);
  LiveSession(const LiveSession&) = delete;
  LiveSession& operator=(const LiveSession&) = delete;

  const std::string& Id() const { return session_id_; }
  /** The product's policy for the session (owner; its quote gate on any thread). */
  const ILivePolicy& Policy() const { return policy_; }

  // --- The engine (owner) ------------------------------------------------------------------------
  /** The session's handle on the engine, lent (shared) to its legs. */
  const std::shared_ptr<LiveEngineHandle>& Engine() const { return engine_handle_; }
  /** The device's media claim (null: none bound — a harness); lent, it outlives the session. */
  void SetMediaClaim(LiveMediaClaim* claim) { claim_ = claim; }
  LiveMediaClaim* MediaClaim() const { return claim_; }
  /** Take the device's media claim for this session (a path is about to start; another session's media lets go). */
  void HoldMediaClaim() {
    if (claim_) {
      (void)claim_->Acquire(session_id_);
    }
  }
  /**
   * Run the engine for this session on `path` (Pair / RelaySeat), sending with `send`: the device's media claim taken
   * for it (another session's media let go), the engine started — or re-pointed when it already runs this session —
   * and the claim marked started. Fails when the claim will not hold this session.
   */
  Roe<void> StartEngineFor(LivePathKind path, MediaPacketSendFn send);
  /**
   * The pair link may go now that the relay seat carries the session (Pair → Relay is a hand-off, never back): true
   * while this session holds the device's media claim (none bound: always). `token` is the claim it holds then.
   */
  bool MayHandOffPair(LiveMediaClaim::Token* token) const;
  /** Run the engine for this session (start, or re-point its send when it already runs it), sending with `send`. */
  Roe<void> StartEngine(MediaPacketSendFn send);
  /** The engine now runs this session for `leg` (after its start held). */
  void NoteEngineStarted(LivePathKind leg);
  /** Stop the engine, whichever session it runs (a drifted engine is worse than a stop). */
  void StopEngine();
  /** The engine runs a session, or is still in packet mode: there is something to stop. */
  bool EngineUp() const { return engine_.IsActive() || engine_.IsPacketMode(); }
  /** The session the engine runs (empty: none), for the owner's logs and its leftover check. */
  std::string EngineRunningSession() const { return engine_.ActiveSessionId(); }

  // --- This device's capture (owner) -------------------------------------------------------------
  void SetMuted(bool muted) { engine_.SetMuted(muted); }
  Roe<void> SetCamera(bool enabled, int display_rotation_degrees);
  bool CameraOn() const { return engine_.IsCameraEnabled(); }
  void RequestKeyframe() { engine_.RequestVideoKeyframe(); }

  // --- The participants (owner) ----------------------------------------------------------------
  /** `who` is in the session, the product says (its roster): admitted, or back. */
  const LiveParticipant& Admit(const LiveParticipantId& who, LiveRole role = LiveRole::PublisherAndSubscriber);
  /** `who`'s sender state, as the product's wire says it (V060). */
  void SetSenderState(const LiveParticipantId& who, const LiveSenderState& sender);
  /**
   * `who` is out of the session, the product says (a leave, the roster, a removal). Their stream goes: at once when
   * liveness did not watch them yet, else with the leave the next step reports (`live_event::Left`). `who` by value: a
   * caller may name them by their own entry's id, which the removal frees.
   */
  void Remove(LiveParticipantId who);
  /**
   * The public key `who` signs in-band signals with (live-products LP002; ML-DSA-65): from the product's link, or the
   * participant's own first signal. A second, different key for an admitted id is refused (trust on first use).
   */
  Roe<void> SetIdentityKey(const LiveParticipantId& who, ByteVector public_key) {
    return participants_.SetIdentityKey(who, std::move(public_key));
  }
  const LiveParticipant* Find(const LiveParticipantId& who) const { return participants_.Find(who); }
  /** This device, as the product names it: its own stream is computed once from it (the view's `local_stream_id`). */
  void SetSelf(const LiveParticipantId& self);
  /**
   * The stream `who` publishes on: the participant's (computed once when admitted), else computed here — the one place
   * the product asks for a stream id (it never hashes an identity itself, LS007).
   */
  uint32_t StreamIdOf(const LiveParticipantId& who) const;
  /** The session and its participants now, whole (owner): the product publishes it in its snapshot. */
  LiveSessionView View() const;

  // --- Whose video is taken (owner) --------------------------------------------------------------
  /**
   * The product's wish (LiveVideoWish): the participants whose video this device receives and decodes, chosen again
   * as they come, go and turn their cameras on or off. One taken anew gets a key frame asked for; one left out has its
   * decoder freed at once and, on a relay, its video unsubscribed (its audio stays). None: no wish, the engine takes
   * the first to send (kDefaultRemoteVideoDecoders).
   */
  void SetVideoWish(std::optional<LiveVideoWish> wish);
  const std::optional<LiveVideoWish>& VideoWish() const { return video_wish_; }
  /** The participants whose video is taken now, in the wish's order (none: no wish). */
  std::optional<std::vector<LiveParticipantId>> VideoTaken() const;
  /** The table, lent to the session's paths. */
  const LiveParticipants& Participants() const override { return participants_; }

  // --- The keys and the liveness watch -----------------------------------------------------------
  /** The session's key ring (one, for its whole life): lent to the leg that seals and opens its frames. */
  const std::shared_ptr<LiveKeyRing>& Keys() const { return keys_; }
  /** The participants' liveness watch (owner only; each clock is its participant's). */
  ParticipantLivenessWatch& Liveness() { return liveness_; }
  /**
   * A 1:1 session's step of its peer's clock (V067 on the pair path, LS009 change 6): the session writes it back and
   * says what changed; a gone peer is not said as a leave (the link's own window ends a 1:1 session).
   */
  void StepPairLiveness(const LiveLivenessInput& in);
  /** The pair stopped carrying: the watch and every clock start over. */
  void ResetLiveness();
  const ParticipantLivenessWatch& Liveness() const { return liveness_; }

  // --- Its paths (owner) -------------------------------------------------------------------------------
  /** Open the relay path (its seat and frame channel with it) on what the product lends; one at a time. */
  LiveRelayPath& OpenRelayPath(LiveRelayPathSpec spec);
  /** The relay path goes (path, seat, then channel; frames a data thread still holds the channel for drop). */
  void CloseRelayPath();
  LiveRelayPath* RelayPath() { return relay_path_.get(); }
  const LiveRelayPath* RelayPath() const { return relay_path_.get(); }
  LiveRelaySeat* RelaySeat() { return relay_seat_.get(); }
  /** The relay path's data plane (shared with the relay's I/O and the engine's send function). */
  const std::shared_ptr<LiveFrameChannel>& FrameChannel() const { return frame_channel_; }
  /** Open the pair path on what the product lends; one at a time. */
  LivePairPath& OpenPairPath(const LivePairPathSpec& spec);
  void ClosePairPath() { pair_path_.reset(); }
  LivePairPath* PairPath() { return pair_path_.get(); }
  const LivePairPath* PairPath() const { return pair_path_.get(); }

  // --- The product's commands to its paths (owner) -----------------------------------------------------
  /** Take the relay seat `at` names (the product's choice of relay, V054); `done` hears how it went. */
  void TakeSeat(LiveSeatAttach at, std::function<void(Roe<void>)> done);
  /** Move the relay seat to the one `at` names (the product's choice, V054): the seat on another relay goes first. */
  void MoveSeat(LiveSeatAttach at, std::function<void(Roe<void>)> done);
  /** Leave the relay seat (a move or a re-pick is the product's to finish). */
  void LeaveSeat();
  /** The session's media stopped: its relay path lets go of everything (flights, seat, streams, liveness, recovery). */
  void StopRelayPath();
  /**
   * Connect the pair to its participant as the product asks (who dials is the product's, V038): the pair path builds the
   * connect's reach from `intent` (calls-through-live CT001).
   */
  void ConnectPair(LivePairConnectParams params, LivePairCallbacks callbacks, const LivePairIntent& intent,
                   LivePairConnectHooks hooks);
  /** Abort the pair's connect in flight: its late completions are no longer current (the path's epoch moved). */
  void AbortPair();

  // --- The session's path (LS009 machine 2: how its bytes flow; S5e step 5) ----------------------------------------
  /** How the session's bytes flow now (the pair's transport; the relay's joins it in S5e step 5b). */
  const LiveSessionPath& Path() const { return path_; }
  /**
   * The path's epoch (LS009's epoch rule): bumped by each command that supersedes the path's earlier work (a pair
   * connect, an abort: a stop and a release abort). Work issued under an older one is no longer current.
   */
  uint64_t PathEpoch() const { return path_epoch_; }
  /** One step of the path: the state moves as `DecidePathStep` says for `event` and `facts`; the step is returned. */
  LivePathStep StepPath(LivePathEvent event, const LivePathFacts& facts);

  // --- The data track (traffic-classes TC009) --------------------------------------------------------
  /**
   * The session's data track: the application's small messages on data channels 0–15, each with a lifetime, asked for
   * again when lost until it passes, then reported lost; handed over as they come. The paths share it (lent to the
   * relay's frame channel and to the pair's receive gate).
   */
  const std::shared_ptr<LiveDataPlane>& Data() const { return data_; }
  /** The application uses data channel `channel` (0–15): subscribed on each stream, and asked of the relay. */
  void EnableDataChannel(uint8_t channel);
  /**
   * Send `message` (at most 4 KiB) on data channel `channel`, kept for `lifetime_ms` (1–60000): through the relay seat
   * when it carries the session, else the pair. Owner.
   */
  Roe<void> SendData(uint8_t channel, uint16_t lifetime_ms, std::span<const uint8_t> message);
  /**
   * How long until StepData has something to do (an ask, a loss, a last frame to send again); nullopt: nothing. Each
   * part counts on its own clock (the relay's and the pair's may differ), so this is a wait, never a time.
   */
  std::optional<int64_t> DataDueInMs() const;
  /** How long it may send nothing (LiveKeepaliveMs; 0: never), and when its keepalive is due (none: no path runs). */
  int64_t KeepaliveMs() const;
  std::optional<int64_t> KeepaliveDueInMs() const;
  /** The data track's step now: its asks go out, its losses to the application, last frames once more. Owner. */
  void StepData();
  /**
   * The clock the data track's wake counts on (the paths' clock; lent, it outlives the session). With it, the session
   * tells the product what the data track finds (`live_event::DataMessage`, `DataLost`) and arms its own wake through
   * the outbox (`live_event::DataWake`, answered with OnDataWake). Owner.
   */
  void SetDataClock(const LiveClock* clock);
  /** The product's answer to `live_event::DataWake`: the data track's step now, and its next wake armed. Owner. */
  void OnDataWake();

  // --- Signals inside the session (live-products LP002) -------------------------------------------------
  /**
   * Start a session that signals inside itself, for a product with no control lane: live's signals travel on the
   * reserved data channel (`kLiveSignalChannel`, which the product's own data may not use), signed with this device's
   * key and checked against each participant's identity key; the session takes the seat `spec` names on its key, and
   * runs that seat itself (its timers come back as `live_event::Work`, which the product hands to `Run`). `seated`
   * hears how the take went. Once per session; the session's outbox and data clock are set first.
   */
  void StartInBand(LiveInBandSpec spec, std::function<void(Roe<void>)> seated);
  /**
   * Joining in band (DESIGN § Joining in band): admit `who` after its `live_event::JoinAsked` (in the session with the
   * key it asked with, its streams taken), or refuse it (told, signed; never heard again in the session). An error: no
   * in-band signals, or no such joiner.
   */
  Roe<void> AdmitJoiner(const LiveParticipantId& who);
  Roe<void> RefuseJoiner(const LiveParticipantId& who, const std::string& reason);
  /** Joining in band: streams heard whose join ask has not come yet (`LiveInBand::Unasked`; 0 with no in-band signals). */
  size_t UnaskedJoiners() const;
  /** The in-band signals (null: the session's product carries its signals itself). */
  LiveInBand* InBand() { return in_band_.get(); }
  /** A signal `from` sent, taken: the session acts on its own (a seat notice, a keyframe asked of it), the rest go up. */
  void OnSignal(const LiveParticipantId& from, const LiveSignal& signal);
  /** The product's answer to `live_event::Work`: the session's own work, now. Owner. */
  void Run(LiveSessionWork& work);
  /** Live's signal message on the reserved channel (`LiveInBand`'s): refused to the product's `SendData`. */
  Roe<void> SendSignalMessage(uint16_t lifetime_ms, std::span<const uint8_t> message);

  // --- Its events ----------------------------------------------------------------------------------
  /** Where the session's events go (the product's handler, on the owner); lent to its paths. */
  void SetOutbox(OwnerOutbox<LiveEvent> outbox);
  const OwnerOutbox<LiveEvent>& Outbox() const { return events_; }

private:
  const std::string session_id_;
  IMediaSessionEngine& engine_;
  const ILivePolicy& policy_;
  const std::shared_ptr<LiveEngineHandle> engine_handle_;
  const std::shared_ptr<LiveKeyRing> keys_ = std::make_shared<LiveKeyRing>();
  // What its relay path tells it about its participants (ILiveParticipantsOwner): the session writes the table.
  void OnLivenessStepped(const ParticipantLivenessStep& step) override { participants_.ApplyLivenessStep(step); }
  void OnStreamDropped(const LiveParticipantId& who) override { participants_.Forget(who); }
  void OnClocksReset() override { participants_.ResetClocks(); }

  LiveSessionPath path_;
  uint64_t path_epoch_ = 0; // the path's epoch (LS009): bumped by each pair connect or abort; 0 = none yet
  LiveParticipants participants_;
  LiveParticipantId self_;
  uint32_t local_stream_id_ = 0;
  std::optional<LiveVideoWish> video_wish_;
  /** The wish's choice now: the participants taken, and their streams (in order); none without a wish. */
  std::optional<std::vector<LiveParticipantId>> video_taken_;
  std::optional<std::vector<uint32_t>> video_taken_streams_;
  /** Choose the taken participants again; a change goes to the engine and the relay path. */
  void ChooseVideo();
  /** The choice to the engine (it runs this session) and the relay path, as it stands. */
  void ApplyVideoChoice();
  ParticipantLivenessWatch liveness_;
  OwnerOutbox<LiveEvent> events_;
  LiveMediaClaim* claim_ = nullptr;
  const std::shared_ptr<LiveDataPlane> data_ = std::make_shared<LiveDataPlane>();
  const LiveClock* data_clock_ = nullptr;
  OwnerExecutor::TimerId data_wake_ = 0;
  /** When this session last sent anything (-1: no path yet); its keepalive counts from it. Media frames go on the
   * engine's thread: they raise media_sent_, which the next data step folds in. */
  int64_t data_sent_ms_ = -1;
  std::shared_ptr<std::atomic<bool>> media_sent_ = std::make_shared<std::atomic<bool>>(false);
  /** Arm the data track's wake at its next due time (none: disarmed). */
  void ArmDataWake();
  /** The plane's handlers: what it finds goes up as the session's events. */
  void BindDataEvents();
  /** The seat carries the session's data now (else the pair). */
  bool DataOnRelay() const;
  // Its paths, in the order they go: the relay path before its seat, the seat before its channel.
  std::shared_ptr<LiveFrameChannel> frame_channel_;
  std::unique_ptr<LiveRelaySeat> relay_seat_;
  std::unique_ptr<LiveRelayPath> relay_path_;
  std::unique_ptr<LivePairPath> pair_path_;
  /** In-band signals and the seat they start on (after the relay path: its host). */
  std::unique_ptr<LiveInBand> in_band_;
  /** Send `message` on data channel `channel`, the reserved one included (SendData's and SendSignalMessage's). */
  Roe<void> SendOnChannel(uint8_t channel, uint16_t lifetime_ms, std::span<const uint8_t> message);
  /** The in-band seat's relay path event (its timers), on the owner. */
  void RunRelayPathEvent(LiveRelayPathEvent& event);
};

/** A session's own work (`live_event::Work`), handed back by the product's runner to `LiveSession::Run`. */
struct LiveSessionWork {
  /** A message on the reserved signal channel, from the publisher of `stream_id`. */
  struct SignalMessage {
    uint32_t stream_id = 0;
    std::vector<uint8_t> message;
  };
  /** The in-band introduction a publisher's joining asked for (one for the events queued before it). */
  struct Ask {};
  std::variant<LiveRelaySeatEvent, LiveRelayPathEvent, SignalMessage, Ask> what;
};

} // namespace pp::live
