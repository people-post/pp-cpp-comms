#pragma once

#include "amp/L1/Clock.h"
#include "amp/link/AmpGuest.h"
#include "live/LiveBundleLogic.h"
#include "live/types/ILiveTransport.h"
#include "mesh/live/LivePaths.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include "live/types/Names.h"

namespace pp::live {

/** A call's paths (call-path-resilience k3), as the mesh's live paths hold them: the one media flows on, and others. */
struct LivePathState {
  LiveLinkKind active_kind = LiveLinkKind::Unknown;
  uint32_t active_gen = 0;
  /** A candidate path is being brought up (migration in flight). */
  bool candidate = false;
  /** k4: a warm fallback path the call can fail over to. */
  bool standby = false;
  LiveLinkKind standby_kind = LiveLinkKind::Unknown;
  /** k4: the call lost its last path and waits (reconnect window) for a new one. */
  bool reconnecting = false;
  /** The previous path is draining after a switch. */
  bool retiring = false;
};

/**
 * A device's 1:1 call-media legs on the mesh's live paths (`mesh::LivePaths`): the call's session on a path set. The
 * mesh owns the paths — opening control and media on a reached link, make-before-break migration, heartbeats, silence,
 * failover, quiet rebind, the reconnect window, de-dupe across paths — and this keeps what is the call's:
 *
 * - its session on the set's control channel: `hello` / `hello_ack`, the dual-dial glare (offerer, then PeerId), busy
 *   (one live call per device), a hello for a call bound to another PeerId, `bye` (K014), the inbound answer;
 * - its media key: frames sealed and opened under the call's key and context, the send guard (A029 H2);
 * - the path choices the calls' policy makes, as `LivePathSpec`s (a move or a standby onto a link of a kind, the
 *   automatic upgrade on or off) and the reconnect window's length;
 * - its lifecycle: the connect deadline, `on_connected` / `on_failed` (Dropped once it had connected) / `on_path_*`.
 *
 * One leg per call (its session id, the path set's tag). An outbound leg opens a set and says `hello` on it; a peer's
 * `hello` arrives as an inbound set, which settles glare against the call's own and is taken (Accept) when the inbound
 * handler answers — with the call's epoch, its roles and this end's pair policy, so a relay-only answerer's set takes
 * relayed paths only, whatever reach the offerer dialed with (LivePairConnectParams::relay_only). The wire is
 * LiveLinkCoordinator's, byte for byte: the session's messages (LiveControlCodec) and the path messages, which the mesh
 * writes (mesh/live/LivePathMessages.h).
 *
 * Threading: any thread calls in; the live paths' events arrive on the Amp lane. State is behind one lock, taken after
 * the lane's and before the live paths' (whose calls post to the lane and never wait); user callbacks run after it is
 * released. Timers (the connect deadline) are Amp lane timers (`lane`), checked against `timer_clock`.
 */
class LivePairLegs {
public:
  /** A migration / standby result. */
  using LinkFinished = std::function<void(Roe<void> result)>;
  /** A connect's result, coded (LiveTransportErr). */
  using LinkConnected = std::function<void(LiveTransportRoe result)>;
  using InboundHandler = LiveInboundHandler;

  /** What a live-paths failure reads as at the call (its coded failure, call-media leg). */
  static LiveTransportFailure FromPaths(const mesh::LivePathFailure& failure);
  static LiveLinkKind KindOf(mesh::PeerLinkKind kind);

  /**
   * On `paths` (the product's: `mesh::LivePaths::Create(connectivity, …)`; a harness's on its runtime) and `lane`, the
   * same Amp's guest view (posts and timers). `timer_clock` outlives the legs: monotonic in the product
   * (MonotonicClock::Process(), also the paths' `Options::timer_clock`), a harness's VirtualClock in tests. The legs
   * own `paths` from Start: Stop stops them.
   */
  LivePairLegs(std::shared_ptr<mesh::LivePaths> paths, pp::amp::AmpGuest lane, const pp::adp::Clock& timer_clock);
  ~LivePairLegs();

  LivePairLegs(const LivePairLegs&) = delete;
  LivePairLegs& operator=(const LivePairLegs&) = delete;

  /** Serve the calls' protocol (the paths' inbound sets). Setup: an app thread. */
  void Start();
  /** Stop the paths (every set closed) and drop every leg (Aborted). Final; idempotent. An app thread, never the lane. */
  void Stop();

  /** See ILiveTransport::SetInboundHandler — called on the lane, answers on any thread. */
  void SetInboundHandler(InboundHandler handler);
  void ClearInboundHandler();

  /** Returns the leg's id at once; `on_finished` when media is ready, or why not. */
  LiveLinkId StartLink(const LivePairConnectParams& params, LivePairCallbacks callbacks, LinkConnected on_finished = {},
                       int timeout_ms = static_cast<int>(kLiveConnectTimeoutMs));

  void CancelLink(LiveLinkId id);
  /** Drop leg `id`; an empty or gone id drops nothing (never another call's leg). */
  void DetachLink(LiveLinkId id);
  /** Drop `session_id`'s leg; another call's is untouched. Empty id: nothing. */
  void DetachSession(const std::string& session_id);
  /**
   * DetachSession unless `session_id`'s leg is active (a hello admitted, connecting, ready) when it runs — under the
   * lock inbound hellos are admitted under, so one that lands after a caller's IsActive() is kept.
   */
  void DetachSessionUnlessActive(const std::string& session_id);
  /** Device level (shutdown): drop every call's leg. */
  void DetachAll();
  /**
   * K014: this end ended the call — a live leg says `bye` on its active path (best effort, no ack; the set's close
   * follows it), then is dropped. Empty or gone id: nothing.
   */
  void HangUpLink(LiveLinkId id);
  /** HangUpLink for `session_id`'s leg: a late hang-up of an ended call leaves the next call alone. */
  void HangUpSession(const std::string& session_id);

  bool IsLinkActive(LiveLinkId id) const;
  bool IsActive() const;
  LiveLinkId PrimaryLinkId() const;
  LivePairConnectParams ActiveParams() const;
  LiveLinkKind ActiveLinkKind() const;
  std::string ActiveRemotePeerId() const;
  /** Any thread: the reliable figures of the link the primary leg's active path rides (what the lane published). */
  LiveLinkCounters ActiveLinkCounters() const;
  LiveLinkPhase LinkPhase(LiveLinkId id) const;
  LivePairSessionPhase Phase() const;
  LiveBundlePhase BundlePhase(LiveLinkId id) const;

  /**
   * k3 make-before-break: move leg `id`'s media onto a link of `kind` to the peer (Relayed: the reach's
   * `exclude_direct`; Direct: a direct or punched link over a relayed one). Either side may; the glare winner's goes
   * ahead. `done` (on the lane) OK once media flows there, else why the call stayed (AlreadyOnLink coded).
   */
  void MigrateLinkToKind(LiveLinkId id, LiveLinkKind kind, LinkFinished done);
  /** k3: the same onto the one Connected link `link` names (tests, tools). */
  void MigrateLink(LiveLinkId id, pp::amp::LinkHandle link, LinkFinished done);
  /** k6 (K003): bring a link of `kind` up as the call's warm standby (`path_add`); TX stays. One per call. */
  void AddStandbyLinkOfKind(LiveLinkId id, LiveLinkKind kind, LinkFinished done);
  LivePathState PathState(LiveLinkId id) const;
  /**
   * k6: whether a relayed call moves onto a direct link to the peer by itself (the mesh's auto-upgrade; the pair
   * policy says, a mobile pair anchors on the relay). On by default; applies to the live legs and every later one.
   */
  void SetAutoMigrateToDirect(bool enable);

  /**
   * One media frame on the call's active path (A029 H2). `instance` is the sender's (the media engine's, with the seq
   * counters it numbers); 0 = this leg's own. A seq that does not move forward on its channel under the same instance
   * and key epoch is refused (it would repeat a nonce). `capture_ts`: when the payload was captured, ms on the
   * instance's clock (V066). Posted to the lane, never waiting for its turn.
   */
  Roe<void> SendMedia(LiveLinkId id, uint8_t channel, const std::vector<uint8_t>& payload, uint32_t seq,
                      uint8_t mark = 0, uint64_t instance = 0, uint32_t capture_ts = 0);
  Roe<void> SendAudio(LiveLinkId id, const std::vector<uint8_t>& opus_payload, uint32_t seq, uint8_t mark = 0);

  // --- The data track (traffic-classes TC009) ----------------------------------------------------
  /**
   * One message on data channel `channel` (0–15), sealed under the leg's key and kept for `lifetime_ms`: the peer asks
   * for it again (a `repair` on the control channel) if it is lost; it goes once more when nothing follows it.
   */
  Roe<void> SendData(LiveLinkId id, uint8_t channel, uint16_t lifetime_ms, const std::vector<uint8_t>& message);
  /** ILiveTransport::SendNote on `session_id`'s leg (V070): sealed under its key, on its control channel. */
  Roe<void> SendNote(const std::string& session_id, const std::vector<uint8_t>& note);
  /** Ask the peer for its frames of data channel `channel` again (a `repair`). */
  Roe<void> AskData(LiveLinkId id, uint8_t channel, const std::vector<uint32_t>& seqs);
  /** The leg's last data frames sent once more when nothing followed them (the owner's step, when DataDueInMs says). */
  void StepData(LiveLinkId id);
  /** How long until StepData has something to do (the legs' clock); nullopt: nothing waits. */
  std::optional<int64_t> DataDueInMs(LiveLinkId id) const;

  /** The live paths under the legs, for their test seams (null after Stop). */
  mesh::LivePaths* PathsForTest() const;
  /** k4: the reconnect window of legs started after this (the calls' policy: kLiveReconnectWindowMs). */
  void SetReconnectWindowForTest(std::chrono::milliseconds window);

private:
  struct Impl;
  std::shared_ptr<Impl> impl_;
};

} // namespace pp::live
