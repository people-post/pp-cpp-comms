#pragma once

#include "live/hub/ILivePolicy.h"
#include "live/hub/ILiveSignals.h"
#include "live/hub/LiveEngineHandle.h"
#include "live/hub/LiveEvents.h"
#include "live/hub/LiveFrameChannel.h"
#include "live/hub/LiveParticipant.h"
#include "live/hub/LiveRelaySeat.h"
#include "live/LiveAdaptation.h"
#include "live/LiveIds.h"
#include "live/ParticipantLiveness.h"
#include "live/LiveKeyRing.h"
#include "live/types/LiveClock.h"
#include "live/types/LiveHealth.h"
#include "common/runtime/OwnerOutbox.h"
#include "common/runtime/OwnerSteps.h"
#include "live/transport/MediaRelayAttach.h"

#include "common/Module.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <unordered_set>
#include <string>
#include <variant>
#include <vector>
#include "live/types/Names.h"

namespace pp::live {

/** What a relay path reports to itself (its timers and deferred steps, through its owner's outbox; the owner hands
 * each back). */
namespace live_relay_path_event {
/** The attach wait's deadline, armed as `armed` (a clear or a re-arm since makes it stale). */
struct AttachWaitDue {
  uint64_t armed = 0;
};
/** The seat's recovery: the next attempt came due (`steady`: the steady pace past the quick attempts). */
struct RetryDue {
  bool steady = false;
};
/** The seat's announce, once more (`kLiveSeatAnnounceRepeat` after it went out): `notice` as it was sent. */
struct AnnounceDue {
  LiveSeatNotice notice;
};
/** The participants' clocks step (armed as `armed`: a stop since makes it stale). */
struct LivenessDue {
  uint64_t armed = 0;
};
/** A deferred step of the path's (it runs as the next event, never inside the flow that asked for it). */
struct Continue {
  uint64_t id = 0;
};
} // namespace live_relay_path_event
using LiveRelayPathEvent = std::variant<live_relay_path_event::AttachWaitDue, live_relay_path_event::RetryDue,
                                        live_relay_path_event::AnnounceDue, live_relay_path_event::LivenessDue,
                                        live_relay_path_event::Continue>;

/** A seat's announce goes out again this long after it went (calls: `call_sfu_attach`'s 2 s repeat, pinned by traces). */
inline constexpr std::chrono::milliseconds kLiveSeatAnnounceRepeat{2'000};

/** What a failed recovery attempt leads to. */
enum class LiveRetryAfterFailure {
  /** A quick attempt failed: the backoff it earned runs, then `RetryDue{steady = false}`. */
  Backoff,
  /** The quick attempts are spent: the owner goes on at the steady pace (`ScheduleSteadyRetry`) from now. */
  SteadyPace,
};

/** One attach of the session to a relay seat (the session's relay, or this device's own): what its commit checks. */
struct LiveSeatAttach {
  /** The relay, its address, and the publisher stream the notice that asked for it named. */
  LiveSeatNotice target;
  /** The relay is this device's own (it hosts the session's seats). */
  bool own_relay = false;
  /** The flight generation when the attach began (its take's number). */
  uint64_t gen_at_start = 0;
  /** The path's stops when the attach began (the path stamps it): a stop since fences it off. */
  uint64_t stops_at_start = 0;
  /** The session's key the attach seals with (the product's, loaded by it). */
  uint32_t epoch = 1;
  ByteVector key;
  /** Inbound frames are dropped until the attach is committed. */
  std::shared_ptr<std::atomic<bool>> frames_ready = std::make_shared<std::atomic<bool>>(false);
};

/**
 * What taking and keeping a relay seat asks of the product holding the session (owner only; it outlives the path). The
 * path runs the mechanism — the attach on the session's relay or this device's own, the commit's generation fence, the
 * engine's start for the seat, the reattach attempt after a lost transport — and asks here for what is the product's:
 * its key, its seat request and rates, its admission checks, the engine's hold, its words, and what the call does at
 * each step.
 */
class ILiveRelayPathHost {
public:
  virtual ~ILiveRelayPathHost() = default;
  /** The product's key for the attach (`at.epoch`, `at.key`), taken into the session's ring; error: none (fail closed). */
  virtual Roe<void> LoadKey(LiveSeatAttach& at) = 0;
  /**
   * The product's seat for `target` in live's words (its role's rates, the seat's auth; calls-through-live CT002): the
   * path makes the mesh's attach request of it.
   */
  virtual LiveRelaySeatRequest SeatAsk(const LiveSeatNotice& target) = 0;
  /** The address the product knows for `relay` (empty: none). */
  virtual std::string RelayAddr(const std::string& relay) = 0;
  /** This device may host the session's seats on its own relay. */
  virtual bool MayHostSeats() = 0;
  /** The uplink a seat on this device's own relay is budgeted (no quote: the product's want). */
  virtual int64_t OwnRelayUpBps() = 0;
  /** This device's publisher stream. */
  virtual uint32_t LocalStream() = 0;
  /** The relay answered an attach (`up_bps`: the quote's uplink): the product's own bookkeeping before the commit. */
  virtual void OnSeatAnswered(const LiveSeatAttach& at, int64_t up_bps) = 0;
  /** The product's admission before the engine starts on the seat; an error aborts the attach (the seat is left). */
  virtual Roe<void> Admits(const LiveSeatAttach& at) = 0;
  /** The product holds the session's media here (there is something to start the engine for). */
  virtual bool HoldsMedia() = 0;
  /** Start (or re-point) the engine for the seat, sending with `send` (the product holds the device's media seat). */
  virtual Roe<void> StartEngine(MediaPacketSendFn send) = 0;
  virtual void StopEngine(const char* why) = 0;
  /** The session is still the one the product runs. */
  virtual bool SessionActive() = 0;
  /** Re-judge adaptation (the product says whether video is allowed). */
  virtual void RefreshAdaptation() = 0;
  /** The seat is live (`fresh`: the engine started for it now, the pair path may go). */
  virtual void OnSeatLive(const LiveSeatAttach& at, bool fresh) = 0;
  /** The reattach after a lost transport: attempt `attempt` starts; it succeeded. */
  virtual void OnReattaching(int attempt) = 0;
  virtual void OnReattached() = 0;
  /** The reattach's quick attempts are spent: it goes on at the steady pace (the product says so to the user). */
  virtual void OnReattachSlow() = 0;
  /** The session's current key, installed into the ring if a seat's keys are live (one that came while attaching). */
  virtual void InstallCurrentKey() = 0;
  /** The product's error for a failure live names by code (its words). */
  virtual Error Failure(LiveErrorCode code) = 0;
  /** The relay says `stream_id` joined or left the session (a seat whose quote asked for publishers); default: none. */
  virtual void OnPublisher(uint32_t /*stream_id*/, bool /*joined*/) {}
};

/** What a relay path asks of the product that holds its session (who else is in it: the session's participants). */
struct LiveRelayPathPorts {
  /** This device as the product names it (none: unknown: the clocks pause and a minted key holds for nobody). */
  std::function<std::optional<LiveParticipantId>()> self;
  /**
   * The product can vouch for who is in the session now (calls: its rows read): false pauses the participants' clocks
   * for the step and takes nobody as left, as an unreadable roster always did (V067). Unset: always.
   */
  std::function<bool()> people_known;
  /** The video channel the path subscribes the others' streams on (the product's level; calls: the default). */
  uint16_t video_channel = 0;
};

/**
 * A session's relay path (live-sessions LS003 3, DESIGN § Components: Path): its way to the others through a seat on a
 * media relay, owning its seat's streams and its recovery (the relay leg and the relay path manager, folded in S5b),
 * and asking the product's `ILivePolicy` at each choice —
 *
 * - **the migrate flight:** one move onto (or between) relays at a time; a generation fences every continuation of an
 *   older one (an attach answering late, a pick's next step), and the relays being attached and attached;
 * - **one take, one next:** a take asked while a flight runs waits for it, at most one (`HoldNext`): nothing cancels a
 *   dial, and the group's version picks which take waits (live-sessions DESIGN § Behaviour changes, "One take, one
 *   next"); leaving a relay for another is asked of the policy (`MayMigrate`);
 * - **the attach wait:** how long a session waits to be told its relay (`ILivePolicy::AttachWait`), its deadline on
 *   the owner's clock, its timer;
 * - **the seat:** taking it (on this device's own relay, or through the session's `LiveRelaySeat`), the commit's
 *   generation fence, the engine's start for it, and the reattach after a lost transport, asking the product's
 *   `ILiveRelayPathHost` for what is the product's;
 * - **the seat's recovery loop:** the attempts after a lost seat, the backoff each failure earns, then the steady
 *   pace (`ILivePolicy::Recovery`), started over on success and on a network move;
 * - **the seat's announce:** telling every other participant the seat the session publishes on (a `LiveSeatNotice`
 *   through the product's `ILiveSignals`), and once more `kLiveSeatAnnounceRepeat` later while the seat is still the
 *   one announced — someone the first fan-out missed (a roster still filling) hears it then;
 * - **the streams it carries:** each publisher announced (a seat notice, `OnSignal`) and each of the session's
 *   participants (`LiveParticipants`, admitted by the product), subscribed on the seat while it carries the media; a publisher's first subscribe asks it for a keyframe
 *   (`LiveKeyframeWanted`, V034); a participant out of the session loses its stream (`DropParticipant`);
 * - **the participants' liveness (V067):** from the first live attach until the media stops, every `step_ms` of the
 *   product's windows, each participant's last fresh frame and the frames no key opened step the session's clocks; what
 *   the step finds comes back as `LiveEvent`s (who left, who is quiet, cut off, taken as gone, given up), which the
 *   product says in its own words.
 *
 * Which relay, who picks it, when to attach, when to announce, what else to tell the others, when to give up a wait
 * and who is in the session are the product's (today calls' group path: V050, V054, V029): it drives the path and acts
 * on what it reports. It holds what it is lent (the session's channel, seat, engine handle, liveness clocks, the
 * product's signals and policy); all of it outlives the path. Passive (LS006): its timers and deferred steps are
 * events through its owner's outbox, handed back (`OnAttachWaitDue`, `OnRetryDue`, `OnAnnounceDue`, `OnLivenessDue`,
 * `OnContinue`). Owner only (`kMediaSessionsOwner`), except `Generation` / `IsGenerationCurrent` and `Seated`, which
 * any thread may read (an attach's still-wanted check runs on the relay's I/O).
 */
class LiveRelayPath : public Module {
public:
  /**
   * What it is lent outlives it (the session's channel, seat, engine handle, participants and their liveness watch; the
   * product's ports).
   */
  LiveRelayPath(LiveSessionId session, LiveFrameChannel& channel, LiveRelaySeat& seat, LiveEngineHandle& engine,
                std::shared_ptr<LiveKeyRing> keys, ILiveParticipantsOwner& participants,
                ParticipantLivenessWatch& liveness, ILiveSignals& signals, const ILivePolicy& policy,
                const LiveClock& clock);
  LiveRelayPath(const LiveRelayPath&) = delete;
  LiveRelayPath& operator=(const LiveRelayPath&) = delete;

  void SetPorts(LiveRelayPathPorts ports) { ports_ = std::move(ports); }
  /** The product's side of taking and keeping a seat (null: none — no attach completes). */
  void SetHost(ILiveRelayPathHost* host) { host_ = host; }
  /** Where its timers and deferred steps go (the owner hands each back). */
  void SetOutbox(OwnerOutbox<LiveRelayPathEvent> outbox) { outbox_ = std::move(outbox); }

  // --- The migrate flight -------------------------------------------------------------------------------------------
  /** The flight generation now (any thread). */
  uint64_t Generation() const { return generation_.load(std::memory_order_acquire); }
  /** A continuation begun at `gen` is still wanted (0: unfenced; any thread). */
  bool IsGenerationCurrent(uint64_t gen) const { return gen == 0 || gen == Generation(); }
  /** Every continuation begun before now is stale (a stop, a decision to stay on the pair). */
  void CancelFlights() { generation_.fetch_add(1, std::memory_order_acq_rel); }
  /** A new flight: earlier ones are fenced off and this one owns the flight; its generation. */
  uint64_t ClaimFlight();
  void ReleaseFlight() { in_flight_ = false; }
  /**
   * A take of the relay (one in flight, one next): its flight generation. A take fences off every earlier one; it ends
   * the flight while nothing newer (another take, a stop) fenced it off. (A take asked while one runs waits as the
   * next: none joins the flight.)
   */
  struct Take {
    uint64_t gen = 0;
  };
  Take BeginTake() { return Take{ClaimFlight()}; }
  /** `take` finished: false when it is stale (fenced off since); else the flight is released. */
  bool EndTake(const Take& take) { return EndFlight(take.gen); }
  /** `take` is still the current one (nothing fenced it off since). */
  bool TakeCurrent(const Take& take) const { return IsGenerationCurrent(take.gen); }
  /** A take claimed at `gen` finished: false when it is stale (fenced off since); else the flight is released. */
  bool EndFlight(uint64_t gen);
  bool InFlight() const { return in_flight_; }
  /** The flight was claimed at `gen` (and none since). */
  bool OwnsFlight(uint64_t gen) const { return flight_gen_ == gen; }
  uint64_t FlightGeneration() const { return flight_gen_; }

  /** The relay an attach is dialing (empty: none). */
  const std::string& AttachingRelay() const { return attaching_relay_; }
  void SetAttachingRelay(std::string relay) { attaching_relay_ = std::move(relay); }
  /** The relay the session's seat is on (empty: none). */
  const std::string& AttachedRelay() const { return attached_relay_; }
  void SetAttachedRelay(std::string relay) { attached_relay_ = std::move(relay); }
  /** The session leaves its relay (the seat goes): neither attached nor attaching. */
  void LeaveRelay();

  /** How a dial starts: this one, the same relay's already dialing (coalesce), or another's (it waits). */
  enum class DialStart : uint8_t { Started, SameRelay, OtherRelay };
  /**
   * The relay a seat is being dialed on now (empty: none): the take in flight. A pick names its relay before it dials
   * (`AttachingRelay`); this is the dial itself, one at a time (one take, one next). It ends when the seat commits,
   * when the dial fails (`EndDial`) and at a stop.
   */
  const std::string& DialingRelay() const { return dialing_relay_; }
  DialStart BeginDial(const std::string& relay);
  /** The dial on `relay` ended (another relay's dial is not this one's to end). */
  void EndDial(const std::string& relay);

  // --- One take, one next -------------------------------------------------------------------------------------------
  /** The policy's word on a move (`ILivePolicy::MayMigrate`). */
  bool MayMigrate(LiveMigration move) const { return policy_.MayMigrate(session_, move); }
  /**
   * A take asked while a flight runs, waiting for it. `Attach` follows the relay the product was told (a notice, a
   * hint); `Move` is the product's own move onto `relay` (a re-pick the session's owner makes). `version` is the
   * group's numbered choice the take is for (0: unnumbered).
   */
  struct NextTake {
    enum class Kind : uint8_t { Attach, Move };
    Kind kind = Kind::Attach;
    std::string relay;
    std::string relay_addr;
    /** The publisher stream the notice named (an attach). */
    uint32_t stream = 0;
    uint64_t version = 0;
  };
  /**
   * Hold `take` as the next one: at most one waits. An older version than the one waiting is ignored, and an attach
   * never replaces a move of the same version (the move is the product's own choice); otherwise the latest wins. True
   * when it is the one waiting now.
   */
  bool HoldNext(NextTake take);
  const std::optional<NextTake>& Next() const { return next_; }
  /** The waiting take, now taken (none: nothing waits). */
  std::optional<NextTake> TakeNext();
  /** Nothing waits any more (`only`: just a waiting take of that kind). */
  void ClearNext(std::optional<NextTake::Kind> only = std::nullopt);

  // --- The attach wait ----------------------------------------------------------------------------------------------
  /**
   * Wait to be told the relay, for the policy's wait (`ILivePolicy::AttachWait`); re-arms. The timer is the wait's only
   * clock: when it comes, the wait is over (no other clock is asked, which may read a moment less).
   */
  void BeginAttachWait();
  /** The wait came to its end with something still under way: it goes on for `more`. */
  void ExtendAttachWait(std::chrono::milliseconds more);
  /** How often this wait was extended (0 once it begins again). */
  int AttachWaitExtensions() const { return attach_extensions_; }
  void ClearAttachWait();
  /** The deadline's timer goes; the wait itself stays (a stop: no expiry may run after it). */
  void CancelAttachWaitTimer();
  bool AttachWaiting() const { return attach_waiting_; }
  /** The deadline came: true when it is the current arm's (the owner then decides: give up, or ExtendAttachWait). */
  bool OnAttachWaitDue(const live_relay_path_event::AttachWaitDue& due);

  // --- The seat's recovery ------------------------------------------------------------------------------------------
  /** The quick attempts are spent (the steady pace from here). */
  bool QuickAttemptsSpent() const;
  /** An attempt starts; its number (from 1 since the last success or network move). */
  int BeginAttempt();
  /** The attempt in flight ended (whatever its outcome, or stale). */
  void AttemptEnded() { attempt_in_flight_ = false; }
  /** The seat is back: the attempts start over. */
  void AttemptSucceeded() { attempts_ = 0; }
  /**
   * Attempt `attempt` failed: a quick one's backoff runs (`RetryDue{false}` after it); past the quick attempts there
   * is none — the steady pace takes over from the failure.
   */
  LiveRetryAfterFailure AttemptFailed(int attempt);
  /** A steady-pace attempt is scheduled. */
  bool SteadyRetryPending() const { return steady_pending_; }
  std::chrono::milliseconds SteadyRetry() const;
  /** Schedule the next attempt at the steady pace (`RetryDue{true}`). */
  void ScheduleSteadyRetry();
  /** A retry came due; its `steady` (a steady one is no longer pending). */
  bool OnRetryDue(const live_relay_path_event::RetryDue& due);
  /**
   * The device's network moved: the attempts spent say nothing about the network now — they start over. True when
   * the loop had stopped at the end of its quick attempts with none in flight (the owner tries again at once).
   */
  bool RestartRecovery();
  /** A fresh seat: no attempts counted. */
  void ResetAttempts() { attempts_ = 0; }
  /** The session's media stopped: no attempts, none in flight. */
  void ResetRecovery();
  int Attempts() const { return attempts_; }
  bool AttemptInFlight() const { return attempt_in_flight_; }

  // --- The seat's announce ------------------------------------------------------------------------------------------
  /** Tell every other participant the seat `notice` names, now and again after `kLiveSeatAnnounceRepeat`. */
  void Announce(const LiveSeatNotice& notice);
  /**
   * The repeat came due: it goes out again when the seat is still the one announced — `seated` (the owner's word: the
   * seat carries the session's media now) on the notice's relay, publishing the notice's stream (`local_stream`).
   */
  void OnAnnounceDue(const live_relay_path_event::AnnounceDue& due, bool seated, uint32_t local_stream);
  // --- The seat ---------------------------------------------------------------------------------------------------------
  /** The seat carries the session's media (owner writes; any thread may read). */
  bool Seated() const { return seated_.load(); }
  void SetSeated(bool on);
  /** A flag mirroring `Seated` that the product's other legs read on their I/O (null: none). */
  void SetSeatedFlag(std::shared_ptr<std::atomic<bool>> flag) { seated_flag_ = std::move(flag); }
  /** Seated, and the engine runs the session. */
  bool LiveOnSeat() const { return Seated() && engine_.Runs(); }
  /** The seat taken on another device's relay, while the session is a guest there (none: own relay, or no seat). */
  const std::optional<LiveSeatNotice>& RemoteSeat() const { return remote_seat_; }
  bool OnRemoteSeat() const { return remote_seat_active_; }
  /** The session's media stopped: no seat, no remote seat. */
  void ForgetSeat();
  /**
   * The device's relay client was replaced (the mesh rewired, or stopped and started), `send` its port: the frames go
   * there and its loss is watched. A client with no session now under a held seat is a lost seat (its loss came while
   * nobody watched), and is taken again as one.
   */
  void OnRelayChanged(std::shared_ptr<LiveSendPort> send);
  /** The seat's health: its relay session, the link to it, the frames no key opened; empty while not seated. */
  LiveRelayHealth Health() const;
  /** Announce this device's seat on `target`'s relay (its publisher stream), while seated with a stream. */
  void AnnounceSeat(const LiveSeatNotice& target);
  /**
   * Take the seat `at` names, the product's claim and key done: on this device's own relay, or through the session's
   * relay seat; the commit (the generation fence, the engine's start, the seat live) runs when the relay answers, on
   * the owner; `done` gets its outcome.
   */
  void TakeSeat(LiveSeatAttach at, std::function<void(Roe<void>)> done);

  /**
   * How an attach to a relay began (calls-through-live C2, the hop service's attach half): its take started (`Started`:
   * `TakeAttached` goes on), the session is on a seat already (`OnSeat`: the seat's relay is now `target`'s), or a
   * take is in flight — on the same relay (`SameRelay`: this joins it) or on another (`OtherRelay`: the product holds
   * this one as the next take, `HoldNext`). Only `Started` begins a dial.
   */
  enum class AttachStart : uint8_t { Started, OnSeat, SameRelay, OtherRelay };
  /** Begin an attach to `target`'s relay: one take at a time (one take, one next). */
  AttachStart BeginAttach(const LiveSeatNotice& target);
  /**
   * The take `BeginAttach` started: the product's key (`ILiveRelayPathHost::LoadKey`), then `TakeSeat`; a take that
   * fails ends its dial, so the next attach may start.
   */
  void TakeAttached(LiveSeatAttach at, std::function<void(Roe<void>)> done);
  /**
   * Leave the seat (the session moves, or re-picks): the relay is told, the seat no longer carries the media, the
   * session is on no relay.
   */
  void LeaveSeat();
  /** Move to the seat `at` names: leave the one on another relay first (if seated there), then take it. */
  void MoveSeat(LiveSeatAttach at, std::function<void(Roe<void>)> done);
  /**
   * The session's media stopped: every flight fenced off, the seat left, no relay, no move waiting, the streams and
   * the liveness watch reset, the recovery cleared.
   */
  void Stop();
  /** The seat's events, back from the queue: an attach's answer, a transport loss (the reattach). */
  void OnSeatEvent(LiveRelaySeatEvent& event);
  /** A seat's transport was lost (or the mesh's relay client came back without the session): reattach, if a guest. */
  void OnSeatLost();
  /** The reattach's next attempt came due (`steady`: past the quick attempts). */
  void OnReattachRetry(bool steady);
  /** The device's network moved: a guest whose reattach had stopped tries again with a fresh budget. */
  void OnNetworkMoved();
  /** A deferred step of the path's, back from the queue. */
  void OnContinue(const live_relay_path_event::Continue& next) { steps_.Run(next.id); }

  // --- The streams it carries ---------------------------------------------------------------------------------------
  /**
   * Subscribe what the seat should carry — the publishers announced, then each participant's stream (this device's
   * aside) — when `seated` (the seat carries the session's media, the owner's word).
   */
  void SyncSubscriptions(bool seated);
  /**
   * A participant's signal, decoded by the product: a seat notice names a publisher's stream, noted (never this
   * device's own) and subscribed when `seated`. Others are not the path's (the product keeps them).
   */
  void OnSignal(const LiveSignal& signal, bool seated);
  /**
   * `who`'s stream goes (they are out of the session, or going): its frames are dropped, the engine lets it go, its clock
   * starts over (a departed participant is gone from the session's table). False: it is this device.
   */
  bool DropParticipant(const LiveParticipantId& who);
  /**
   * Whose video the seat takes (LiveSession::SetVideoWish's choice): a stream subscribed already has its video
   * unsubscribed when it leaves the list, and subscribed again with a key frame asked of its publisher when it comes
   * back; a stream subscribed later takes its video only if listed. None: every stream's video (first come, the
   * engine's limit).
   */
  void SetWantedVideo(std::optional<std::vector<uint32_t>> streams);

  // --- The keys (the product mints and sends them; the ring and V068's hold are the session's) -----------------------
  /**
   * An attach takes the session's key `epoch` into the ring: a first attach seals with it at once; a later one finds it
   * held (an older or the same epoch changes nothing, so a superseded attach cannot move the ring back, nor end a
   * rotation's hold, V068).
   */
  void TakeKey(uint32_t epoch, const ByteVector& key) const;
  /**
   * The session moved to key `epoch` while a seat is live: rotations reach the ring the seat's frames use. A key
   * `minted_here` seals once each other participant is seen sealing with it (they hold it), or at the bound (V068).
   * False: no seat's keys are live (nothing to install).
   */
  bool InstallKey(uint32_t epoch, const ByteVector& key, bool minted_here);

  // --- Adaptation (V024) ----------------------------------------------------------------------------------------------
  /** The relay's quote for this device's uplink (per user), from the seat's answer: adaptation's budget. */
  void SetQuotedUpBps(int64_t up_bps) { quoted_up_bps_ = up_bps; }
  int64_t QuotedUpBps() const { return quoted_up_bps_; }
  /**
   * Judge the engine's targets now: the user's camera wish under the product's leave (`video_allowed`), the mute, the
   * quote's budget and the path's pressure (the engine's and the relay's); a pause for pressure ends only once the path
   * has been steady (LiveAdaptationSteadier). Logged when the decision changes.
   */
  void RefreshAdaptation(bool camera_wanted, bool video_allowed);

  // --- The participants' liveness -----------------------------------------------------------------------------------
  /** Step the clocks from now on, every `step_ms` (a watch running stays as it is). */
  void StartLivenessWatch();
  /** The session's media stopped: no more steps, the clocks start over. */
  void StopLivenessWatch();
  /**
   * The step came due: when it is the current watch's, the clocks step (`our_media_live`: the owner's side carries the
   * session — on the seat, nothing being moved or recovered) and the next is armed, and what the step found goes up
   * as `LiveEvent`s through the session's outbox (`SetEvents`), in order. False: a stale step, nothing ran. The
   * product drops each departed participant (`DropParticipant`); a `GaveUp` is the last.
   */
  bool OnLivenessDue(const live_relay_path_event::LivenessDue& due, bool our_media_live);
  /** Where what the path finds goes, as `LiveEvent`s (the session's outbox, lent: `LiveSession::Outbox`). */
  void SetEvents(OwnerOutbox<LiveEvent> events) { events_ = std::move(events); }

private:
  void TakeOwnRelaySeat(LiveSeatAttach at, std::function<void(Roe<void>)> done);
  void TakeSeatThroughRelay(LiveSeatAttach at, std::function<void(Roe<void>)> done);
  /** The mesh's attach request for `target`: of the host's seat in live's words, else the host's own request. */
  MediaRelayAttachRequest SeatRequestFor(const LiveSeatNotice& target);
  void AttachThroughSeat(LiveSeatAttach at, MediaRelayAttachHooks hooks, std::function<void(Roe<void>)> done,
                         bool reattach);
  std::function<void(mesh::MediaDataFrame)> FrameSink(const LiveSeatAttach& at);
  Roe<void> CommitSeat(const LiveSeatAttach& at, int64_t up_bps);
  bool OwnsAttachFlight(const LiveSeatAttach& at) const;
  Roe<void> StartSeatMedia(const LiveSeatAttach& at);
  void MarkSeatLive(const LiveSeatAttach& at, bool fresh_start);
  void Defer(std::function<void()> step);
  // The reattach after a lost transport (a guest's: the engine stays live).
  bool MayReattach() const;
  void StartReattachAttempt();
  void Reattach(std::function<void(Roe<void>)> done);
  Roe<void> CommitReattach(const LiveSeatAttach& at, int64_t up_bps);

  void Subscribe(uint32_t stream_id);
  void AskKeyframeOnFirstSubscribe(uint32_t stream_id);
  /** Its publisher sends a key frame (V034). */
  void AskKeyframe(uint32_t stream_id);
  bool VideoWanted(uint32_t stream_id) const { return !wanted_video_ || wanted_video_->contains(stream_id); }
  void ScheduleLivenessStep();
  ParticipantLivenessSample LivenessSample(bool our_media_live) const;

  /** Whose video the seat takes (none: every stream's); the streams subscribed, and those whose video is. */
  std::optional<std::unordered_set<uint32_t>> wanted_video_;
  std::unordered_set<uint32_t> subscribed_;
  std::unordered_set<uint32_t> video_subscribed_;
  const LiveSessionId session_;
  LiveFrameChannel& channel_;
  LiveRelaySeat& seat_;
  LiveEngineHandle& engine_;
  const std::shared_ptr<LiveKeyRing> keys_;
  /** The session's participants: read, and told what the path found (the session writes them). */
  ILiveParticipantsOwner& people_;
  const LiveParticipants& participants_;
  ParticipantLivenessWatch& liveness_;
  ILiveSignals& signals_;
  const ILivePolicy& policy_;
  const LiveClock& clock_;
  LiveRelayPathPorts ports_;
  ILiveRelayPathHost* host_ = nullptr;
  OwnerSteps steps_;

  std::atomic<bool> seated_{false};
  std::shared_ptr<std::atomic<bool>> seated_flag_;
  std::optional<LiveSeatNotice> remote_seat_;
  bool remote_seat_active_ = false;
  OwnerOutbox<LiveRelayPathEvent> outbox_;
  OwnerOutbox<LiveEvent> events_;

  int64_t quoted_up_bps_ = 0;
  LiveAdaptationSteadier adaptation_steadier_;
  /** The last adaptation decision logged ("video=… reason=…"). */
  std::string adaptation_logged_;

  bool liveness_watching_ = false;
  /** Announced streams heard with no participant on them, told once (`live_event::Heard`) while they stay so. */
  std::set<uint32_t> heard_unclaimed_;
  /** Tell the product of the announced streams heard that no participant publishes on (MC003 5). */
  void ReportUnclaimedStreamsHeard();
  /** Bumped at each stop: a step armed before it is stale. */
  uint64_t liveness_armed_ = 0;
  pp::OwnerExecutor::TimerId liveness_timer_ = 0;
  LiveRecovery SeatRecovery() const { return policy_.Recovery(session_, LiveLoss::RelaySeat); }
  void ArmAttachWaitTimer(std::chrono::milliseconds wait);

  // The migrate flight.
  std::atomic<uint64_t> generation_{0};
  /** Bumped at each stop: every attach begun before it is fenced off at its commit. */
  uint64_t stops_ = 0;
  bool in_flight_ = false;
  uint64_t flight_gen_ = 0;
  std::string attaching_relay_;
  std::string attached_relay_;
  std::optional<NextTake> next_;
  std::string dialing_relay_;

  // The attach wait.
  bool attach_waiting_ = false;
  int attach_extensions_ = 0;
  pp::OwnerExecutor::TimerId attach_timer_ = 0;
  /** Bumped at each arm and cancel: a deadline for an earlier arm is stale. */
  uint64_t attach_armed_ = 0;

  // The seat's recovery.
  int attempts_ = 0;
  bool attempt_in_flight_ = false;
  bool steady_pending_ = false;
};

} // namespace pp::live
