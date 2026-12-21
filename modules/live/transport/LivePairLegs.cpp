#include "live/transport/LivePairLegs.h"

#include "mesh/live/LivePathLogic.h"

#include "live/LiveControlCodec.h"
#include "live/LiveDataTrack.h"
#include "live/LivePairSessionLogic.h"
#include "crypto/SodiumUtil.h"
#include "mesh/l4/shared/MediaFrame.h"
#include "mesh/types/MediaChannel.h"
#include "common/CodedFailure.h"
#include "common/Logger.h"
#include "common/LogText.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
#include "live/types/Names.h"

namespace pp::live {

namespace {

/** A time on the legs' timer clock (ms); unset = never. */
using LegTime = std::optional<int64_t>;

/** Dogfood filter matches CallLifecycle|StartDuplex — keep that token in messages. */
logging::Logger& LegLog() {
  static logging::Logger log = logging::getLogger("CallMediaLeg");
  return log;
}

const char* PhaseName(const LiveBundlePhase phase) {
  switch (phase) {
    case LiveBundlePhase::Idle:
      return "Idle";
    case LiveBundlePhase::OutboundHello:
      return "OutboundHello";
    case LiveBundlePhase::InboundHello:
      return "InboundHello";
    case LiveBundlePhase::AwaitingMedia:
      return "AwaitingMedia";
    case LiveBundlePhase::MediaReady:
      return "MediaReady";
    case LiveBundlePhase::Closing:
      return "Closing";
  }
  return "?";
}

/** A note's associated data: the leg's frame context and a label, so a note never opens as a frame or a frame as one. */
std::string NoteContext(const std::string& frame_context) {
  return frame_context + "|note";
}

std::vector<uint8_t> Utf8Body(const std::string& utf8) {
  return std::vector<uint8_t>(utf8.begin(), utf8.end());
}

LiveTransportFailure Fail(const LiveTransportErr code, const std::string& why) {
  return LiveTransportFailure::Of(code, why);
}

LiveTransportFailure Aborted() {
  return LiveTransportFailure::Of(LiveTransportErr::Aborted, "call-media aborted");
}

/** A move's or standby's result as the calls read it: the code a LiveTransportErr (AlreadyOnLink: nothing to move). */
Roe<void> MoveResult(const mesh::LivePathRoe& moved) {
  if (moved) {
    return Roe<void>();
  }
  const LiveTransportFailure failure = LivePairLegs::FromPaths(moved.error());
  return Error(static_cast<int32_t>(failure.GetCode()), failure.message);
}

/** The reach a move or standby onto a link of `kind` asks for (the calls reached the peer just before). */
mesh::LivePathSpec SpecForKind(const LiveLinkKind kind) {
  mesh::LivePathSpec spec;
  spec.reach.mode = mesh::PeerReachMode::Reach;
  spec.reach.exclude_direct = kind == LiveLinkKind::Relayed;
  return spec;
}

/** One set's identity for its events: filled under the legs' lock right after the set is made, read under it. */
struct SetTag {
  uint64_t id = 0;
};

} // namespace

struct LivePairLegs::Impl : std::enable_shared_from_this<Impl> {
  /** One call's leg: its session, and the path sets it rides (the mesh's). */
  struct Call {
    LiveLinkId leg_id{};
    std::string session_id;
    LiveBundlePhase phase = LiveBundlePhase::Idle;
    bool offerer = false;
    /** The peer's role from its hello (glare); unset until one arrived. */
    std::optional<bool> remote_offerer;
    bool local_cancel = false;
    bool finished = true;
    LivePairConnectParams params;
    LivePairCallbacks callbacks;
    LinkConnected on_finished;
    LegTime deadline;
    /** The deadline timer armed last (an older one that fires does nothing). */
    uint64_t deadline_gen = 0;
    /** The peer's authenticated PeerId (an inbound set's, or the outbound set's link once control is up). */
    std::string remote_peer_id;
    /** This end's set: its hello goes out on it. Null: none, or yielded to the peer's (glare). */
    std::shared_ptr<mesh::LivePathSet> out;
    /** The peer's set: its hello came on it. */
    std::shared_ptr<mesh::LivePathSet> in;
    /** The set the call's media rides once ready (`out` or `in`); the other is closed then. */
    std::shared_ptr<mesh::LivePathSet> live;
    /** k4: the live set lost its last path and waits the reconnect window. */
    bool reconnecting = false;
    /**
     * A fresh hello from the call's own peer while its live set still carries media: held until that set's path is
     * lost (the peer tore it down and redialed, its close still on the way — then the hello is taken, as k4) or
     * kHeldHelloMs pass (a stray retry, or a peer migrating by hello: refused as busy, k3-0).
     */
    struct HeldHello {
      std::shared_ptr<mesh::LivePathSet> set;
      std::string peer_id;
      std::vector<uint8_t> first;
      uint64_t gen = 0;
    };
    std::optional<HeldHello> held_hello;
    /**
     * This end's pair policy is relay only — from its connect params (outbound) or its answer (inbound), either one:
     * every set of the call is opened or taken relay-only.
     */
    bool relay_only = false;
    /** For SendMedia callers that name no sender instance (tests, SendAudio): this leg's own. */
    uint64_t own_instance = mesh::NewMediaSenderInstance();
    /** One per leg, as the media key is (A029 H2): each (channel, seq) once under an instance and epoch. */
    std::shared_ptr<mesh::MediaFrameSendGuard> send_guard = std::make_shared<mesh::MediaFrameSendGuard>();
    /** The data track's sending end (TC009): its own instance, numbering and kept frames. */
    std::shared_ptr<LiveDataSender> data_sender = std::make_shared<LiveDataSender>();
    uint64_t data_instance = mesh::NewMediaSenderInstance();

    /** The set that carries the call now: the live one, else this end's, else the peer's. */
    std::shared_ptr<mesh::LivePathSet> Carrier() const { return live ? live : out ? out : in; }
  };

  Impl(std::shared_ptr<mesh::LivePaths> live_paths, pp::amp::AmpGuest amp_lane, const pp::adp::Clock& timer_clock)
      : paths(std::move(live_paths)), lane(amp_lane), clock(timer_clock) {}

  const std::shared_ptr<mesh::LivePaths> paths;
  const pp::amp::AmpGuest lane;
  const pp::adp::Clock& clock;

  mutable std::mutex mu;
  /**
   * User callbacks captured while `mu` is held, run by CallbackLock once it is released: the transport and the calls
   * re-enter the legs from them (PrimaryLinkId / IsActive), and `mu` is not recursive.
   */
  std::vector<std::function<void()>> pending_user_cbs;

  struct CallbackLock {
    explicit CallbackLock(Impl& impl) : impl_(impl), lock_(impl.mu) {}
    ~CallbackLock() { unlock(); }
    CallbackLock(const CallbackLock&) = delete;
    CallbackLock& operator=(const CallbackLock&) = delete;
    void unlock() {
      if (!lock_.owns_lock()) {
        return;
      }
      std::vector<std::function<void()>> pending;
      pending.swap(impl_.pending_user_cbs);
      lock_.unlock();
      for (auto& fn : pending) {
        fn();
      }
    }
    Impl& impl_;
    std::unique_lock<std::mutex> lock_;
  };

  InboundHandler inbound;
  std::atomic<bool> started{false};
  std::atomic<bool> stopped{false};
  /** k3: a relayed call moves onto a direct link to the peer as soon as one is up (the mesh's auto-upgrade). */
  std::atomic<bool> auto_upgrade{true};
  /** k4: the calls' reconnect window, each set's (mu). */
  std::chrono::milliseconds reconnect_window{kLiveReconnectWindowMs};
  /** Held hellos so far (mu): a timer for an older one does nothing. */
  uint64_t held_hello_gen = 0;
  std::atomic<uint64_t> next_leg_id{1};
  /** session id → leg (mu). */
  std::unordered_map<std::string, std::unique_ptr<Call>> calls;

  int64_t NowMs() const { return clock.NowMs(); }

  // ---- lookups (mu) ------------------------------------------------------------------------------------------------

  Call* Find(const std::string& session_id) {
    const auto it = calls.find(session_id);
    return it == calls.end() ? nullptr : it->second.get();
  }

  Call* FindByLeg(const LiveLinkId id) {
    if (!id) {
      return nullptr;
    }
    for (auto& [_, call] : calls) {
      if (call->leg_id.value == id.value) {
        return call.get();
      }
    }
    return nullptr;
  }
  const Call* FindByLeg(const LiveLinkId id) const { return const_cast<Impl*>(this)->FindByLeg(id); }

  /** The call a device shows: a ready one, else the first one under way. */
  Call* Primary() {
    Call* ready = nullptr;
    Call* active = nullptr;
    for (auto& [_, call] : calls) {
      if (call->phase == LiveBundlePhase::Idle) {
        continue;
      }
      if (call->phase == LiveBundlePhase::MediaReady) {
        ready = call.get();
      } else if (!active) {
        active = call.get();
      }
    }
    return ready ? ready : active;
  }
  const Call* Primary() const { return const_cast<Impl*>(this)->Primary(); }

  bool OtherCallBusy(const std::string& except_session_id) const {
    for (const auto& [id, call] : calls) {
      if (id == except_session_id) {
        continue;
      }
      if (call->phase == LiveBundlePhase::InboundHello && !call->out && call->in &&
          call->in->State().phase == mesh::LivePathState::Phase::Closed) {
        continue; // its peer's set ended before the answer (unreported until then): no call to be busy with
      }
      if (call->phase == LiveBundlePhase::MediaReady || call->phase == LiveBundlePhase::AwaitingMedia ||
          call->phase == LiveBundlePhase::InboundHello) {
        return true;
      }
    }
    return false;
  }

  /** `set` is one of `call`'s now (a set the call let go of is not). */
  static bool Holds(const std::shared_ptr<mesh::LivePathSet>& slot, const uint64_t set_id) {
    return slot && slot->Id() == set_id;
  }

  /**
   * The dual-dial glare winner (antisymmetric): offerer beats answerer; equal roles fall back to the PeerId order.
   * The peer's role comes from its hello; until one arrived, the complementary role (a normal call).
   */
  bool LocalWins(const Call& call, const std::string& remote_peer_id) const {
    return LocalWinsPairGlareForRoles(call.offerer, call.remote_offerer.value_or(!call.offerer), lane.LocalPeerId(),
                                      remote_peer_id.empty() ? call.remote_peer_id : remote_peer_id);
  }

  mesh::LivePathSetOptions SetOptions(const Call& call) const {
    mesh::LivePathSetOptions options;
    options.tag = call.session_id;
    options.offerer = call.offerer;
    options.remote_offerer = call.remote_offerer;
    options.media_epoch = call.params.media_epoch;
    options.relay_only = call.relay_only;
    options.reconnect_window = reconnect_window;
    return options;
  }

  /** The events of a set of `session_id`'s; each finds the call again, and acts only while the set is still its. */
  mesh::LivePathEvents Events(const std::string& session_id, const std::shared_ptr<SetTag>& tag) {
    std::weak_ptr<Impl> weak = weak_from_this();
    mesh::LivePathEvents events;
    events.on_ready = [weak, session_id, tag]() {
      if (auto self = weak.lock()) {
        self->OnReady(session_id, *tag);
      }
    };
    events.on_control = [weak, session_id, tag](const std::vector<uint8_t>& message) {
      if (auto self = weak.lock()) {
        self->OnControl(session_id, *tag, message);
      }
    };
    events.on_media = [weak, session_id, tag](const mesh::LiveMediaFrame& frame) {
      if (auto self = weak.lock()) {
        self->OnMedia(session_id, *tag, frame);
      }
    };
    events.on_path_changed = [weak, session_id, tag](const mesh::PeerLinkKind kind, const uint32_t gen) {
      if (auto self = weak.lock()) {
        self->OnPathChanged(session_id, *tag, kind, gen);
      }
    };
    events.on_path_lost = [weak, session_id, tag]() {
      if (auto self = weak.lock()) {
        self->OnPathLost(session_id, *tag);
      }
    };
    events.on_paths_gone = [weak, session_id, tag](const mesh::LivePathsGone why) {
      if (auto self = weak.lock()) {
        self->OnPathsGone(session_id, *tag, why);
      }
    };
    return events;
  }

  // ---- ends (mu) ---------------------------------------------------------------------------------------------------

  void FinishCall(Call& call, LiveTransportRoe result) {
    if (call.finished) {
      return;
    }
    call.finished = true;
    LinkConnected cb = std::move(call.on_finished);
    call.on_finished = {};
    if (cb) {
      pending_user_cbs.push_back([cb = std::move(cb), result = std::move(result)]() mutable { cb(std::move(result)); });
    }
  }

  /** Drop the leg: its sets closed quietly (the peer reads a close without `bye` as a lost path, K014). */
  void Erase(const std::string& session_id) {
    Call* call = Find(session_id);
    if (!call) {
      return;
    }
    for (auto* slot : {&call->live, &call->out, &call->in}) {
      if (*slot) {
        (*slot)->Close(/*say_bye=*/false);
        slot->reset();
      }
    }
    if (call->held_hello) {
      call->held_hello->set->Close(false);
    }
    calls.erase(session_id);
  }

  void TearDown(Call& call, const bool finish_with_abort, const bool notify_failed,
                const LiveTransportFailure& failure) {
    const std::string& fail_message = failure.message;
    const std::string session_id = call.session_id;
    LegLog().info << "CallMediaLeg teardown call_id=" << pp::logging::LogId(session_id)
                  << " peer=" << pp::logging::LogId(call.params.peer_key) << " phase=" << PhaseName(call.phase)
                  << " abort=" << (finish_with_abort ? 1 : 0) << " notify=" << (notify_failed ? 1 : 0)
                  << " reason=" << fail_message;
    const bool was_ready = call.phase == LiveBundlePhase::MediaReady;
    call.local_cancel = call.local_cancel || finish_with_abort;
    call.phase = LiveBundlePhase::Closing;
    if (!call.finished) {
      if (finish_with_abort) {
        FinishCall(call, Aborted());
      } else {
        if (notify_failed && call.callbacks.on_failed && !fail_message.empty()) {
          pending_user_cbs.push_back([on_failed = call.callbacks.on_failed, failure]() { on_failed(failure); });
        }
        FinishCall(call, failure);
      }
    } else if (was_ready && notify_failed && !finish_with_abort && call.callbacks.on_failed) {
      // K014: a leg that connected finished at MediaReady, but its end still goes up — as a dropped call, never
      // left for the product's connect-health timer to call a connect timeout.
      const LiveTransportFailure dropped = Fail(
          LiveTransportErr::Dropped, ::pp::detail::AppendFrom("amp call-media: call dropped", "leg", fail_message));
      pending_user_cbs.push_back([on_failed = call.callbacks.on_failed, dropped]() { on_failed(dropped); });
    }
    Erase(session_id);
  }

  void TearDownAll(const bool skip_idle) {
    std::vector<std::string> ids;
    for (const auto& [id, call] : calls) {
      if (!skip_idle || LiveBundlePhaseIsActive(call->phase)) {
        ids.push_back(id);
      }
    }
    for (const auto& id : ids) {
      if (Call* call = Find(id)) {
        TearDown(*call, /*finish_with_abort=*/true, /*notify_failed=*/false, Aborted());
      }
    }
  }

  // ---- the connect deadline ----------------------------------------------------------------------------------------

  /** Arm `call`'s deadline timer: a lane timer, checked against the timer clock when it fires (and re-armed). */
  void ArmDeadline(Call& call) {
    if (!call.deadline || stopped.load(std::memory_order_acquire)) {
      return;
    }
    const uint64_t gen = ++call.deadline_gen;
    const int64_t remaining = std::max<int64_t>(*call.deadline - NowMs(), 1);
    lane.PostAfter(std::chrono::milliseconds(remaining),
                   [weak = weak_from_this(), session_id = call.session_id, gen]() {
                     if (auto self = weak.lock()) {
                       self->OnDeadline(session_id, gen);
                     }
                   });
  }

  void OnDeadline(const std::string& session_id, const uint64_t gen) {
    CallbackLock lock(*this);
    Call* call = Find(session_id);
    if (!call || call->deadline_gen != gen || call->finished || !call->deadline ||
        call->phase == LiveBundlePhase::MediaReady || !LiveBundlePhaseIsActive(call->phase)) {
      return;
    }
    if (NowMs() < *call->deadline) {
      ArmDeadline(*call); // Amp's clock ran ahead of the timer clock (a wall-clock step): wait the rest
      return;
    }
    LegLog().info << "CallMediaLeg timeout call_id=" << pp::logging::LogId(session_id)
                  << " peer=" << pp::logging::LogId(call->params.peer_key) << " phase=" << PhaseName(call->phase)
                  << " role=" << (call->offerer ? "offerer" : "answerer");
    TearDown(*call, /*finish_with_abort=*/false, /*notify_failed=*/false,
             Fail(LiveTransportErr::Timeout, "amp call-media connect timed out"));
  }

  // ---- outbound ----------------------------------------------------------------------------------------------------

  /** Dual dial: StartLink arrived after the peer's hello already made this call's leg. */
  bool AdoptOutboundIntoExisting(Call& existing, const LiveLinkId leg_id, const bool local_offerer,
                                 const bool relay_only, LivePairCallbacks& callbacks, LinkConnected& on_finished,
                                 const int timeout_ms) {
    const auto phase = existing.phase;
    if (phase != LiveBundlePhase::InboundHello && phase != LiveBundlePhase::AwaitingMedia &&
        phase != LiveBundlePhase::MediaReady) {
      return false;
    }
    existing.leg_id = leg_id;
    existing.offerer = local_offerer; // our own role: authoritative over what the inbound hello implied
    if (relay_only && !existing.relay_only) {
      existing.relay_only = true; // taken at the answer, if it has not come yet (else the answer's policy holds)
      if (phase != LiveBundlePhase::InboundHello) {
        LegLog().warning << "CallMediaLeg relay-only dial joined a leg already taken call_id="
                         << pp::logging::LogId(existing.session_id);
      }
    }
    existing.deadline = NowMs() + (timeout_ms > 0 ? timeout_ms : kLiveConnectTimeoutMs);
    ArmDeadline(existing);
    // The inbound handler may not have answered yet.
    if (!existing.callbacks.on_audio && !existing.callbacks.on_media && !existing.callbacks.on_connected) {
      existing.callbacks = std::move(callbacks);
    }
    if (existing.finished) {
      // Media was ready (or the leg failed) before the dialer's callback was attached.
      LinkConnected cb = std::move(on_finished);
      if (cb) {
        LiveTransportRoe result =
            phase == LiveBundlePhase::MediaReady ? LiveTransportRoe{} : LiveTransportRoe(Aborted());
        pending_user_cbs.push_back(
            [cb = std::move(cb), result = std::move(result)]() mutable { cb(std::move(result)); });
      }
      return true;
    }
    existing.on_finished = std::move(on_finished);
    return true;
  }

  void BeginOutbound(const LiveLinkId leg_id, const LivePairConnectParams& params, LivePairCallbacks callbacks,
                     LinkConnected on_finished, const int timeout_ms) {
    CallbackLock lock(*this);
    if (stopped.load(std::memory_order_acquire)) {
      if (on_finished) {
        pending_user_cbs.push_back([on_finished = std::move(on_finished)]() { on_finished(Aborted()); });
      }
      return;
    }
    if (Call* existing = Find(params.session_id)) {
      if (AdoptOutboundIntoExisting(*existing, leg_id, params.offerer, params.relay_only, callbacks, on_finished,
                                    timeout_ms)) {
        return;
      }
      TearDown(*existing, /*finish_with_abort=*/true, /*notify_failed=*/false, Aborted());
    }
    // One call's media at a time on a device: a new outbound leg ends the others (p2p-av-calls V056).
    TearDownAll(/*skip_idle=*/true);

    auto owned = std::make_unique<Call>();
    Call& call = *owned;
    call.leg_id = leg_id;
    call.session_id = params.session_id;
    call.params = params;
    call.callbacks = std::move(callbacks);
    call.on_finished = std::move(on_finished);
    call.finished = false;
    call.offerer = params.offerer;
    call.relay_only = params.relay_only;
    const int64_t within_ms = timeout_ms > 0 ? timeout_ms : kLiveConnectTimeoutMs;
    call.deadline = NowMs() + within_ms;
    call.phase = LiveBundlePhase::OutboundHello;
    calls.emplace(params.session_id, std::move(owned));
    ArmDeadline(call);

    LegLog().info << "CallMediaLeg outbound begin call_id=" << pp::logging::LogId(params.session_id)
                  << " peer=" << pp::logging::LogId(params.peer_key)
                  << " role=" << (params.offerer ? "offerer" : "answerer")
                  << " relay_only=" << (params.relay_only ? 1 : 0);
    // Relay only: the open, and every path the set takes after, relayed (the mesh holds it).
    mesh::LivePathSpec spec;
    spec.relay_only = params.relay_only;
    auto tag = std::make_shared<SetTag>();
    std::weak_ptr<Impl> weak = weak_from_this();
    call.out = paths->Open(params.peer_key, spec, SetOptions(call), std::chrono::milliseconds(within_ms),
                           Events(params.session_id, tag),
                           [weak, session_id = params.session_id, tag](mesh::LivePathRoe opened) {
                             if (auto self = weak.lock()) {
                               self->OnOutboundControl(session_id, *tag, std::move(opened));
                             }
                           });
    tag->id = call.out ? call.out->Id() : 0;
  }

  /** The outbound set's control channel is up (say hello on it), or why not. */
  void OnOutboundControl(const std::string& session_id, const SetTag& tag, mesh::LivePathRoe opened) {
    CallbackLock lock(*this);
    Call* call = Find(session_id);
    if (!call || !Holds(call->out, tag.id)) {
      return; // the call let go of this set (glare yield, a new leg): it was closed then
    }
    if (!opened) {
      LegLog().info << "CallMediaLeg OpenChannel fail call_id=" << pp::logging::LogId(session_id)
                    << " peer=" << pp::logging::LogId(call->params.peer_key) << " err=" << opened.error().message;
      call->out.reset();
      if (call->phase == LiveBundlePhase::OutboundHello && !call->in) {
        TearDown(*call, false, false, FromPaths(opened.error()));
      }
      return;
    }
    if (call->phase != LiveBundlePhase::OutboundHello) {
      call->out->Close(false); // the peer's hello took the call meanwhile (we lost glare)
      call->out.reset();
      return;
    }
    const mesh::LivePathState state = call->out->State();
    if (call->remote_peer_id.empty()) {
      call->remote_peer_id = state.peer_id; // the link's authenticated PeerId (the open named a dial key)
    }
    call->out->SendControl(
        Utf8Body(EncodeLiveHello(call->params.session_id, call->params.media_epoch, call->params.offerer)));
    LegLog().info << "CallMediaLeg hello sent call_id=" << pp::logging::LogId(session_id)
                  << " peer=" << pp::logging::LogId(call->params.peer_key)
                  << " path=" << mesh::PeerLinkKindName(state.active_kind)
                  << " role=" << (call->params.offerer ? "offerer" : "answerer");
  }

  void HandleHelloAck(const std::string& session_id, const SetTag& tag, const LiveControl& ack) {
    CallbackLock lock(*this);
    Call* call = Find(session_id);
    if (!call) {
      return;
    }
    LiveHelloAckContext ctx;
    ctx.phase = call->phase;
    ctx.ack_ok = ack.ok;
    ctx.from_outbound_control = Holds(call->out, tag.id);
    ctx.offerer = call->offerer;
    ctx.local_wins_glare = LocalWins(*call, {});
    ctx.refused_for_glare = !ack.ok && ack.error == "glare";
    switch (DecideLiveHelloAck(ctx)) {
      case LiveHelloAckDecision::IgnoreStale:
        return;
      case LiveHelloAckDecision::YieldOutbound:
        call->out->Close(false);
        call->out.reset();
        if (call->in) {
          call->phase = LiveBundlePhase::InboundHello;
        }
        return;
      case LiveHelloAckDecision::Fail:
        TearDown(*call, false, false,
                 Fail(LiveTransportErr::HelloRejected,
                      "amp call-media: hello rejected" + (ack.error.empty() ? std::string() : " (" + ack.error + ")")));
        return;
      case LiveHelloAckDecision::ProceedToMedia: {
        call->phase = LiveBundlePhase::AwaitingMedia;
        // Media after the session's answer (an older peer drops a media channel that comes first).
        call->out->OpenMedia([weak = weak_from_this(), session_id, set_id = tag.id](mesh::LivePathRoe opened) {
          auto self = weak.lock();
          if (!self || opened) {
            return; // ready follows (on_ready)
          }
          CallbackLock lock(*self);
          Call* now = self->Find(session_id);
          if (now && Holds(now->out, set_id) && now->phase == LiveBundlePhase::AwaitingMedia) {
            now->out.reset(); // the paths closed it
            self->TearDown(*now, false, false,
                           Fail(LiveTransportErr::ChannelFailed,
                                ::pp::detail::AppendFrom("amp call-media: media channel open failed", "paths",
                                                         opened.error().message)));
          }
        });
        return;
      }
    }
  }

  // ---- inbound -----------------------------------------------------------------------------------------------------

  /** How long a fresh hello waits for its call's live path to end (the paths' silence to lose it, and a margin). */
  static constexpr int64_t kHeldHelloMs = mesh::kLivePathActiveSilenceLostMs + 1000;

  /** Under `mu`: answer a held hello as busy, on its own set (k3-0), and close that set only. */
  static void RefuseHeldHello(Call::HeldHello& held) {
    held.set->SendControl(Utf8Body(EncodeLiveHelloAck(false, "busy")));
    held.set->Close(false);
  }

  /** Under `mu` (Call::held_hello): hold `set`'s hello; one held before it is refused (the newer redial wins). */
  void HoldHello(Call& call, const std::shared_ptr<mesh::LivePathSet>& set, const std::string& peer_id,
                 const std::vector<uint8_t>& first) {
    if (call.held_hello) {
      RefuseHeldHello(*call.held_hello);
    }
    const uint64_t gen = ++held_hello_gen;
    call.held_hello = Call::HeldHello{set, peer_id, first, gen};
    LegLog().info << "CallMediaLeg fresh hello held for the live set's end call_id="
                  << pp::logging::LogId(call.session_id);
    lane.PostAfter(std::chrono::milliseconds(kHeldHelloMs),
                   [weak = weak_from_this(), session_id = call.session_id, gen]() {
                     if (auto self = weak.lock()) {
                       CallbackLock lock(*self);
                       Call* held_call = self->Find(session_id);
                       if (held_call && held_call->held_hello && held_call->held_hello->gen == gen) {
                         LegLog().info << "CallMediaLeg inbound hello reject call_id=" << pp::logging::LogId(session_id)
                                       << " reason=busy (held)";
                         RefuseHeldHello(*held_call->held_hello);
                         held_call->held_hello.reset();
                       }
                     }
                   });
  }

  /** Under `mu`: the call's live path ended — a hello held for it goes through as the peer's redial (k4). */
  void ReleaseHeldHello(Call& call) {
    if (!call.held_hello) {
      return;
    }
    Call::HeldHello held = std::move(*call.held_hello);
    call.held_hello.reset();
    pending_user_cbs.push_back([weak = weak_from_this(), held = std::move(held)]() {
      if (auto self = weak.lock()) {
        self->OnInboundSet(held.set, held.peer_id, held.first);
      }
    });
  }

  /** A peer's set: its first control message, which must be the call's `hello`. On the lane. */
  void OnInboundSet(const std::shared_ptr<mesh::LivePathSet>& set, const std::string& peer_id,
                    const std::vector<uint8_t>& first) {
    const auto hello = DecodeLiveControl(std::string(first.begin(), first.end()));
    if (!hello || hello->type != LiveControlType::Hello || hello->session_id.empty()) {
      set->Close(false);
      return;
    }
    std::optional<LivePairConnectParams> ask;
    InboundHandler handler;
    {
      CallbackLock lock(*this);
      ask = AdmitInboundHello(set, peer_id, *hello, first);
      handler = inbound;
    }
    if (!ask) {
      return;
    }
    if (!handler) {
      RejectHelloWithoutHandler(set, hello->session_id);
      return;
    }
    // The handler answers when it knows (the calls owner waits for the media key without a thread), from any thread.
    handler(*ask, [weak = weak_from_this(), set, peer_id, session_id = hello->session_id](
                      LivePairConnectParams answer_params, LivePairCallbacks answer_cbs) mutable {
      if (auto self = weak.lock()) {
        self->AckInboundHello(set, peer_id, session_id, std::move(answer_params), std::move(answer_cbs));
      }
    });
  }

  /**
   * Under `mu`: settle a hello against the call's leg (a hello for another peer, a reconnecting leg, busy, glare) and take its set, or
   * refuse it on its own set. The params to ask the inbound handler with when it is taken.
   */
  std::optional<LivePairConnectParams> AdmitInboundHello(const std::shared_ptr<mesh::LivePathSet>& set,
                                                         const std::string& peer_id, const LiveControl& hello,
                                                         const std::vector<uint8_t>& first) {
    const std::string& session_id = hello.session_id;
    Call* target = Find(session_id);
    // Once a call's leg is bound to a peer, a hello for it from another PeerId (anyone who learned the call
    // id can dial) neither joins it nor replaces it while it reconnects.
    const bool from_another_peer =
        target && !target->remote_peer_id.empty() && !peer_id.empty() && target->remote_peer_id != peer_id;
    if (target && !from_another_peer && !target->reconnecting && target->live &&
        target->phase == LiveBundlePhase::MediaReady) {
      // Busy, or the peer's redial whose old set's close is still on the way (Amp keeps no order across a link's
      // channels; on another link, none either): which, the old path's end tells. Hold it till then.
      HoldHello(*target, set, peer_id, first);
      return std::nullopt;
    }
    if (target && target->reconnecting && !from_another_peer) {
      // k4: a peer that lost the path the old way (tear down, redial) sends a fresh hello: take it instead of
      // waiting out the window for a migration it will never send.
      LegLog().info << "CallMediaLeg fresh hello replaces reconnecting call_id=" << pp::logging::LogId(session_id);
      Erase(session_id);
      target = nullptr;
    }
    bool created = false;
    if (!target) {
      auto call = std::make_unique<Call>();
      call->session_id = session_id;
      // A call born from the peer's hello: we hold the other role. (An answerer's hello can reach the offerer
      // before its own media starts; the offerer then joins this leg.)
      call->offerer = !hello.sender_offerer;
      call->params.session_id = session_id;
      call->params.media_epoch = hello.media_epoch;
      call->params.offerer = call->offerer;
      target = call.get();
      calls.emplace(session_id, std::move(call));
      created = true;
    }
    const auto saved_remote_offerer = target->remote_offerer;
    target->remote_offerer = hello.sender_offerer;
    LiveInboundHelloContext ctx;
    ctx.phase = target->phase;
    ctx.has_outbound_control = target->out != nullptr;
    ctx.offerer = target->offerer;
    ctx.local_wins_glare = LocalWins(*target, peer_id);
    ctx.other_bundle_busy = OtherCallBusy(session_id);
    ctx.from_another_peer = from_another_peer;
    const auto decision = DecideLiveInboundHello(ctx);
    if (decision == LiveInboundHelloDecision::RejectBusy || decision == LiveInboundHelloDecision::RejectGlare ||
        decision == LiveInboundHelloDecision::RejectPeer) {
      // Decided before the leg is touched: a refused hello answers and closes only its own set (evicting the live
      // call's channel first sent the peer a close and failed the call).
      target->remote_offerer = saved_remote_offerer;
      const char* reason = decision == LiveInboundHelloDecision::RejectBusy    ? "busy"
                           : decision == LiveInboundHelloDecision::RejectGlare ? "glare"
                                                                               : "peer";
      LegLog().info << "CallMediaLeg inbound hello reject call_id=" << pp::logging::LogId(session_id)
                    << " peer=" << pp::logging::LogId(peer_id) << " reason=" << reason;
      set->SendControl(Utf8Body(EncodeLiveHelloAck(false, reason)));
      set->Close(false);
      if (created) {
        calls.erase(session_id);
      }
      return std::nullopt;
    }
    if (decision == LiveInboundHelloDecision::AcceptAndYield && target->out) {
      target->out->Close(false); // lost glare: the peer's set carries the call
      target->out.reset();
    }
    if (target->in) {
      target->in->Close(false); // a newer hello on a new set replaces it
    }
    target->in = set;
    target->phase = LiveBundlePhase::InboundHello;
    if (target->params.peer_key.empty()) {
      target->params.peer_key = peer_id;
    }
    if (target->remote_peer_id.empty()) {
      target->remote_peer_id = peer_id;
    }
    target->finished = false;
    if (!target->deadline) {
      target->deadline = NowMs() + kLiveConnectTimeoutMs;
      ArmDeadline(*target);
    }
    // Taken at the answer (AckInboundHello), not here: the set's options hold what only the answer knows — this end's
    // pair policy (relay only) and the call's epoch — and a set's options are fixed when it is taken.
    LegLog().info << "CallMediaLeg inbound hello call_id=" << pp::logging::LogId(session_id)
                  << " peer=" << pp::logging::LogId(peer_id)
                  << " decision=" << (decision == LiveInboundHelloDecision::AcceptAndYield ? "yield" : "accept")
                  << " local_offerer=" << (target->offerer ? 1 : 0);

    LivePairConnectParams params;
    params.session_id = session_id;
    params.media_epoch = hello.media_epoch;
    params.offerer = hello.sender_offerer;
    params.peer_key = peer_id;
    return params;
  }

  void RejectHelloWithoutHandler(const std::shared_ptr<mesh::LivePathSet>& set, const std::string& session_id) {
    set->SendControl(Utf8Body(EncodeLiveHelloAck(false, "no handler")));
    set->Close(false);
    CallbackLock lock(*this);
    Call* call = Find(session_id);
    if (!call || call->in != set) {
      return;
    }
    call->in.reset();
    if (!call->out) {
      Erase(session_id);
    } else {
      call->phase = LiveBundlePhase::OutboundHello;
    }
  }

  /** The handler's answer (any thread): `hello_ack` and await the peer's media, or refuse. */
  void AckInboundHello(const std::shared_ptr<mesh::LivePathSet>& set, const std::string& peer_id,
                       const std::string& session_id, LivePairConnectParams answer_params,
                       LivePairCallbacks answer_cbs) {
    CallbackLock lock(*this);
    Call* call = Find(session_id);
    if (!call || call->phase != LiveBundlePhase::InboundHello || call->in != set) {
      return;
    }
    if (call->out && LocalWins(*call, {})) {
      call->in->Close(false); // our own hello wins: the peer yields to it
      call->in.reset();
      call->phase = LiveBundlePhase::OutboundHello;
      return;
    }
    if (answer_params.media_key.empty() || answer_params.session_id.empty()) {
      set->SendControl(Utf8Body(EncodeLiveHelloAck(false, "rejected")));
      TearDown(*call, false, false, Fail(LiveTransportErr::HelloRejected, "amp call-media: inbound rejected"));
      return;
    }
    if (!call->leg_id) {
      call->leg_id = LiveLinkId{next_leg_id.fetch_add(1, std::memory_order_relaxed)};
    }
    if (set->State().phase == mesh::LivePathState::Phase::Closed) {
      // The peer's set ended while the call waited for its answer (its close goes unreported before the set is
      // taken): nothing to answer on.
      TearDown(*call, false, false, Fail(LiveTransportErr::Closed, "call-media stream closed before the answer"));
      return;
    }
    call->relay_only = call->relay_only || answer_params.relay_only;
    call->params = std::move(answer_params);
    call->params.relay_only = call->relay_only;
    call->callbacks = std::move(answer_cbs);
    // The handler may remap peer_key (an account: key for the mixer's stream ids); the leg keeps the PeerId.
    if (!peer_id.empty()) {
      call->params.peer_key = peer_id;
    }
    call->phase = LiveBundlePhase::AwaitingMedia;
    // Taken with the call's epoch, roles and this end's pair policy: relay only holds on every path the set takes,
    // whatever reach the peer dialed with. Then the answer, on it (both posted to the lane, in this order).
    auto tag = std::make_shared<SetTag>();
    tag->id = set->Id();
    set->Accept(SetOptions(*call), Events(session_id, tag));
    LegLog().info << "CallMediaLeg inbound answered call_id=" << pp::logging::LogId(session_id)
                  << " relay_only=" << (call->relay_only ? 1 : 0);
    set->SendControl(Utf8Body(EncodeLiveHelloAck(true)));
  }

  // ---- the sets' events (the lane) ---------------------------------------------------------------------------------

  /** `set` by value: it is one of the call's slots, which this resets. */
  void EnterMediaReady(Call& call, std::shared_ptr<mesh::LivePathSet> set) {
    if (call.phase == LiveBundlePhase::MediaReady) {
      return;
    }
    call.phase = LiveBundlePhase::MediaReady;
    call.live = set;
    for (auto* other : {&call.out, &call.in}) {
      if (*other && *other != set) {
        (*other)->Close(false); // the call rides one set
      }
      other->reset();
    }
    call.live->SetAutoUpgrade(auto_upgrade.load(std::memory_order_relaxed));
    LegLog().info << "CallMediaLeg media ready call_id=" << pp::logging::LogId(call.session_id)
                  << " peer=" << pp::logging::LogId(call.params.peer_key);
    if (call.callbacks.on_connected) {
      pending_user_cbs.push_back(call.callbacks.on_connected);
    }
    FinishCall(call, {});
  }

  void OnReady(const std::string& session_id, const SetTag& tag) {
    CallbackLock lock(*this);
    Call* call = Find(session_id);
    if (!call) {
      return;
    }
    if (Holds(call->out, tag.id) && call->phase == LiveBundlePhase::AwaitingMedia) {
      EnterMediaReady(*call, call->out);
    } else if (Holds(call->in, tag.id) && call->phase == LiveBundlePhase::AwaitingMedia) {
      EnterMediaReady(*call, call->in); // a set is taken at the answer: never ready before it
    }
  }

  void OnControl(const std::string& session_id, const SetTag& tag, const std::vector<uint8_t>& message) {
    const auto parsed = DecodeLiveControl(std::string(message.begin(), message.end()));
    if (!parsed) {
      return;
    }
    switch (parsed->type) {
      case LiveControlType::HelloAck:
        HandleHelloAck(session_id, tag, *parsed);
        return;
      case LiveControlType::Bye:
        HandleBye(session_id, tag);
        return;
      case LiveControlType::Repair:
        HandleRepair(session_id, tag, *parsed);
        return;
      case LiveControlType::Note:
        HandleNote(session_id, tag, *parsed);
        return;
      default:
        return; // a hello on a set the call holds already, or a type this end does not know
    }
  }

  /** The peer asks for our data frames again (TC009): those the leg still keeps go as they were sealed. */
  void HandleRepair(const std::string& session_id, const SetTag& tag, const LiveControl& repair) {
    std::shared_ptr<mesh::LivePathSet> set;
    std::shared_ptr<LiveDataSender> sender;
    {
      CallbackLock lock(*this);
      Call* call = Find(session_id);
      if (!call || call->phase != LiveBundlePhase::MediaReady || !Holds(call->live, tag.id)) {
        return;
      }
      set = call->live;
      sender = call->data_sender;
    }
    for (auto& frame : sender->Resend(repair.data_channel, repair.seqs, clock.NowMs())) {
      (void)set->Send(std::move(frame));
    }
  }

  /** V070: a note from the peer, sealed under the call's key: opened here, handed to the call; one that does not open is
   * dropped. */
  void HandleNote(const std::string& session_id, const SetTag& tag, const LiveControl& note) {
    LivePairConnectParams params;
    std::function<void(const std::vector<uint8_t>&)> on_note;
    {
      CallbackLock lock(*this);
      Call* call = Find(session_id);
      if (!call || call->phase != LiveBundlePhase::MediaReady || !Holds(call->live, tag.id) ||
          !call->callbacks.on_note) {
        return;
      }
      params = call->params;
      on_note = call->callbacks.on_note;
    }
    auto bytes = crypto::Base64Decode(note.sealed);
    if (!bytes) {
      return;
    }
    auto frame = mesh::DecodeMediaDataFrame(*bytes);
    if (!frame) {
      return;
    }
    auto plain = mesh::OpenMediaFrame(params.media_key, NoteContext(params.frame_context), params.media_epoch, *frame);
    if (!plain || plain->size() > kLiveNoteMaxBytes) {
      LegLog().info << "CallMediaLeg note that does not open under the call's key dropped call_id="
                    << pp::logging::LogId(session_id);
      return;
    }
    on_note(*plain);
  }

  /** K014: the peer ended the call. The leg goes now; its call's end comes on the control lane. */
  void HandleBye(const std::string& session_id, const SetTag& tag) {
    CallbackLock lock(*this);
    Call* call = Find(session_id);
    if (!call || !Holds(call->live, tag.id) || call->phase != LiveBundlePhase::MediaReady || call->local_cancel) {
      return;
    }
    LegLog().info << "CallMediaLeg peer ended the call (bye) call_id=" << pp::logging::LogId(session_id);
    if (call->callbacks.on_remote_ended) {
      pending_user_cbs.push_back(call->callbacks.on_remote_ended);
    }
    TearDown(*call, false, false,
             Fail(LiveTransportErr::StreamClosed, "amp call-media: the peer ended the call (bye)"));
  }

  void OnMedia(const std::string& session_id, const SetTag& tag, const mesh::LiveMediaFrame& frame) {
    LivePairCallbacks cbs;
    LivePairConnectParams params;
    {
      CallbackLock lock(*this);
      Call* call = Find(session_id);
      if (!call || call->phase != LiveBundlePhase::MediaReady || !Holds(call->live, tag.id)) {
        return;
      }
      cbs = call->callbacks;
      params = call->params;
    }
    auto decoded = mesh::DecodeMediaDataFrame(frame.frame);
    if (!decoded) {
      return;
    }
    auto plain = mesh::OpenMediaFrame(params.media_key, params.frame_context, params.media_epoch, *decoded);
    if (!plain) {
      return;
    }
    decoded->payload = std::move(*plain);
    const auto channel = static_cast<uint8_t>(decoded->channel_id);
    if (cbs.on_media) {
      const LiveFrameInfo info{
          .seq = decoded->seq, .mark = decoded->mark, .capture_ts = decoded->capture_ts, .instance = decoded->instance};
      cbs.on_media(channel, info, decoded->payload);
    } else if (channel == mesh::kMediaChannelAudio && cbs.on_audio) {
      cbs.on_audio(decoded->payload);
    }
  }

  void OnPathChanged(const std::string& session_id, const SetTag& tag, const mesh::PeerLinkKind kind,
                     const uint32_t gen) {
    CallbackLock lock(*this);
    Call* call = Find(session_id);
    if (!call || !Holds(call->live, tag.id)) {
      return;
    }
    call->reconnecting = false;
    LegLog().info << "CallMediaLeg path changed call_id=" << pp::logging::LogId(session_id)
                  << " path=" << mesh::PeerLinkKindName(kind) << " path_gen=" << gen;
    if (call->callbacks.on_path_changed) {
      pending_user_cbs.push_back([cb = call->callbacks.on_path_changed, kind = KindOf(kind)]() { cb(kind); });
    }
  }

  void OnPathLost(const std::string& session_id, const SetTag& tag) {
    CallbackLock lock(*this);
    Call* call = Find(session_id);
    if (!call || !Holds(call->live, tag.id)) {
      return;
    }
    call->reconnecting = true;
    if (call->callbacks.on_path_lost) {
      pending_user_cbs.push_back(call->callbacks.on_path_lost);
    }
    ReleaseHeldHello(*call); // the peer's redial, held for this
  }

  /** A set of the call's is gone by itself: a live one had no path within the window; one not ready failed. */
  void OnPathsGone(const std::string& session_id, const SetTag& tag, const mesh::LivePathsGone why) {
    CallbackLock lock(*this);
    Call* call = Find(session_id);
    if (!call) {
      return;
    }
    const std::string what = std::string("live paths gone: ") + mesh::LivePathsGoneName(why);
    if (Holds(call->live, tag.id)) {
      call->live.reset();
      LegLog().warning << "CallMediaLeg " << what << " call_id=" << pp::logging::LogId(session_id);
      // Reported up as a dropped call (TearDown: the leg had connected).
      TearDown(*call, false, true,
               Fail(LiveTransportErr::Closed, why == mesh::LivePathsGone::ReconnectWindow
                                                  ? "amp call-media: no path within the reconnect window"
                                                  : "amp call-media: " + what));
      return;
    }
    if (Holds(call->out, tag.id)) {
      call->out.reset();
      if (call->in || !LiveBundlePhaseIsActive(call->phase)) {
        return; // the peer's set carries the call (glare)
      }
    } else if (Holds(call->in, tag.id)) {
      call->in.reset();
      if (call->out && call->phase == LiveBundlePhase::OutboundHello) {
        return; // dual dial: the peer's set ended while ours goes on (we won glare, or it gave up)
      }
      if (!LiveBundlePhaseIsActive(call->phase)) {
        return;
      }
    } else {
      return;
    }
    switch (why) {
      case mesh::LivePathsGone::Timeout:
        TearDown(*call, false, false,
                 Fail(LiveTransportErr::Timeout, "amp call-media connect timed out (" + what + ")"));
        return;
      case mesh::LivePathsGone::ClosedByPeer:
        // The peer closing or resetting the stream is a clean end (the calls keep a call the hop carries).
        TearDown(*call, false, true, Fail(LiveTransportErr::StreamClosed, "call-media stream closed (peer_close)"));
        return;
      case mesh::LivePathsGone::LinkLost:
      case mesh::LivePathsGone::ReconnectWindow:
        TearDown(*call, false, true, Fail(LiveTransportErr::Closed, "amp call-media: peer link lost"));
        return;
      case mesh::LivePathsGone::Closed:
        TearDown(*call, false, false, Fail(LiveTransportErr::Closed, "call-media stream closed (" + what + ")"));
        return;
    }
  }
};

// ---- LivePairLegs ---------------------------------------------------------------------------------------------------

LiveTransportFailure LivePairLegs::FromPaths(const mesh::LivePathFailure& failure) {
  using mesh::LivePathErr;
  LiveTransportErr code = LiveTransportErr::Generic;
  switch (failure.GetCode()) {
    case LivePathErr::Ok:
      code = LiveTransportErr::Ok;
      break;
    case LivePathErr::NotStarted:
      code = LiveTransportErr::NotStarted;
      break;
    case LivePathErr::BadRequest:
      code = LiveTransportErr::BadRequest;
      break;
    case LivePathErr::NoAddress:
    case LivePathErr::Unreachable:
    case LivePathErr::VersionMismatch: // the peer answered in another version: as the reach reads it (unreachable)
      code = LiveTransportErr::Unreachable;
      break;
    case LivePathErr::Busy:
    case LivePathErr::HandshakeFailed:
      code = LiveTransportErr::LinkFailed;
      break;
    case LivePathErr::Refused:
    case LivePathErr::RefusedNoHandler:
      code = LiveTransportErr::ChannelFailed;
      break;
    case LivePathErr::LinkGone:
      code = LiveTransportErr::StaleLink; // the link went under the open — the next attempt dials fresh
      break;
    case LivePathErr::Timeout:
      code = LiveTransportErr::Timeout;
      break;
    case LivePathErr::AlreadyOnLink:
      code = LiveTransportErr::AlreadyOnLink;
      break;
    case LivePathErr::Closed:
      code = LiveTransportErr::Closed;
      break;
    case LivePathErr::InProgress:
    case LivePathErr::NotReady:
    case LivePathErr::StandbyPresent:
    case LivePathErr::PeerRefused:
    case LivePathErr::RelayOnly:
      code = LiveTransportErr::Generic;
      break;
  }
  return LiveTransportFailure::Of(
      code, ::pp::detail::AppendFrom("amp call-media", mesh::LivePathErrName(failure.GetCode()), failure.message));
}

LiveLinkKind LivePairLegs::KindOf(const mesh::PeerLinkKind kind) {
  switch (kind) {
    case mesh::PeerLinkKind::Direct:
    case mesh::PeerLinkKind::Punched:
      return LiveLinkKind::Direct;
    case mesh::PeerLinkKind::Relayed:
      return LiveLinkKind::Relayed;
    case mesh::PeerLinkKind::Unknown:
      break;
  }
  return LiveLinkKind::Unknown;
}

LivePairLegs::LivePairLegs(std::shared_ptr<mesh::LivePaths> paths, pp::amp::AmpGuest lane,
                           const pp::adp::Clock& timer_clock)
    : impl_(std::make_shared<Impl>(std::move(paths), lane, timer_clock)) {}

LivePairLegs::~LivePairLegs() {
  Stop();
}

void LivePairLegs::Start() {
  if (!impl_->paths || impl_->stopped.load(std::memory_order_acquire) ||
      impl_->started.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  const bool serving = impl_->paths->Serve([weak = std::weak_ptr<Impl>(impl_)](std::shared_ptr<mesh::LivePathSet> set,
                                                                               const std::string& peer_id,
                                                                               const std::vector<uint8_t>& first) {
    if (auto impl = weak.lock()) {
      impl->OnInboundSet(set, peer_id, first);
    } else {
      set->Close(false);
    }
  });
  if (!serving) {
    LegLog().warning << "CallMediaLeg not serving the calls' protocol (another port serves it)";
  }
}

void LivePairLegs::Stop() {
  if (impl_->stopped.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  impl_->started.store(false, std::memory_order_release);
  // The paths first (every set closed on the lane, no event after), never under the legs' lock: the lane takes it.
  if (impl_->paths) {
    impl_->paths->Stop();
  }
  Impl::CallbackLock lock(*impl_);
  impl_->inbound = nullptr;
  impl_->TearDownAll(/*skip_idle=*/false);
}

void LivePairLegs::SetInboundHandler(InboundHandler handler) {
  Impl::CallbackLock lock(*impl_);
  impl_->inbound = std::move(handler);
}

void LivePairLegs::ClearInboundHandler() {
  Impl::CallbackLock lock(*impl_);
  impl_->inbound = nullptr;
}

LiveLinkId LivePairLegs::StartLink(const LivePairConnectParams& params, LivePairCallbacks callbacks,
                                   LinkConnected on_finished, const int timeout_ms) {
  if (!impl_->started.load(std::memory_order_acquire)) {
    if (on_finished) {
      if (impl_->stopped.load(std::memory_order_acquire)) {
        on_finished(Fail(LiveTransportErr::NotStarted, "call-media service not started"));
      } else {
        impl_->lane.PostToIo([on_finished = std::move(on_finished)]() mutable {
          on_finished(Fail(LiveTransportErr::NotStarted, "call-media service not started"));
        });
      }
    }
    return {};
  }
  if (params.peer_key.empty() || params.session_id.empty() || params.media_key.empty()) {
    if (on_finished) {
      const char* which = params.peer_key.empty() ? "peer_key" : params.session_id.empty() ? "call_id" : "media_key";
      LegLog().info << "CallMediaLeg reject invalid params missing=" << which
                    << " call_id=" << pp::logging::LogId(params.session_id)
                    << " peer=" << pp::logging::LogId(params.peer_key) << " media_key_len=" << params.media_key.size();
      impl_->lane.PostToIo([on_finished = std::move(on_finished)]() mutable {
        on_finished(Fail(LiveTransportErr::BadRequest, "amp call-media: invalid connect params"));
      });
    }
    return {};
  }
  const LiveLinkId leg_id{impl_->next_leg_id.fetch_add(1, std::memory_order_relaxed)};
  // On the lane, after what was posted before (a peer's hello admitted there first is adopted, not torn down).
  impl_->lane.PostToIo([weak = std::weak_ptr<Impl>(impl_), leg_id, params, callbacks = std::move(callbacks),
                        on_finished = std::move(on_finished), timeout_ms]() mutable {
    if (auto impl = weak.lock()) {
      impl->BeginOutbound(leg_id, params, std::move(callbacks), std::move(on_finished), timeout_ms);
    } else if (on_finished) {
      on_finished(Aborted());
    }
  });
  return leg_id;
}

void LivePairLegs::CancelLink(const LiveLinkId id) {
  DetachLink(id);
}

void LivePairLegs::DetachLink(const LiveLinkId id) {
  Impl::CallbackLock lock(*impl_);
  if (Impl::Call* call = impl_->FindByLeg(id)) {
    impl_->TearDown(*call, true, false, Aborted());
  }
}

void LivePairLegs::DetachSession(const std::string& session_id) {
  if (session_id.empty()) {
    return;
  }
  Impl::CallbackLock lock(*impl_);
  if (Impl::Call* call = impl_->Find(session_id)) {
    impl_->TearDown(*call, true, false, Aborted());
  }
}

void LivePairLegs::DetachSessionUnlessActive(const std::string& session_id) {
  if (session_id.empty()) {
    return;
  }
  Impl::CallbackLock lock(*impl_);
  if (Impl::Call* call = impl_->Find(session_id); call && !LiveBundlePhaseIsActive(call->phase)) {
    impl_->TearDown(*call, true, false, Aborted());
  }
}

void LivePairLegs::DetachAll() {
  Impl::CallbackLock lock(*impl_);
  impl_->TearDownAll(/*skip_idle=*/false);
}

void LivePairLegs::HangUpLink(const LiveLinkId id) {
  Impl::CallbackLock lock(*impl_);
  Impl::Call* call = impl_->FindByLeg(id);
  if (!call) {
    return;
  }
  if (call->live && call->phase == LiveBundlePhase::MediaReady) {
    call->live->Close(/*say_bye=*/true); // K014: `bye` on the active path, ahead of the close
    call->live.reset();
    LegLog().info << "CallMediaLeg bye call_id=" << pp::logging::LogId(call->session_id);
  }
  impl_->TearDown(*call, true, false, Aborted());
}

void LivePairLegs::HangUpSession(const std::string& session_id) {
  LiveLinkId leg{};
  {
    std::lock_guard lock(impl_->mu);
    if (const Impl::Call* call = session_id.empty() ? nullptr : impl_->Find(session_id)) {
      leg = call->leg_id;
    }
  }
  if (leg) {
    HangUpLink(leg);
  } else if (!session_id.empty()) {
    DetachSession(session_id); // a leg not answered yet has no id: nothing to say bye on
  }
}

bool LivePairLegs::IsLinkActive(const LiveLinkId id) const {
  std::lock_guard lock(impl_->mu);
  const Impl::Call* call = impl_->FindByLeg(id);
  return call && LiveBundlePhaseIsActive(call->phase);
}

bool LivePairLegs::IsActive() const {
  std::lock_guard lock(impl_->mu);
  const Impl::Call* call = impl_->Primary();
  return call && LiveBundlePhaseIsActive(call->phase);
}

LiveLinkId LivePairLegs::PrimaryLinkId() const {
  std::lock_guard lock(impl_->mu);
  const Impl::Call* call = impl_->Primary();
  return call ? call->leg_id : LiveLinkId{};
}

LivePairConnectParams LivePairLegs::ActiveParams() const {
  std::lock_guard lock(impl_->mu);
  const Impl::Call* call = impl_->Primary();
  return call ? call->params : LivePairConnectParams{};
}

std::string LivePairLegs::ActiveRemotePeerId() const {
  std::lock_guard lock(impl_->mu);
  const Impl::Call* call = impl_->Primary();
  return call ? call->remote_peer_id : std::string{};
}

LiveLinkKind LivePairLegs::ActiveLinkKind() const {
  std::shared_ptr<mesh::LivePathSet> set;
  {
    std::lock_guard lock(impl_->mu);
    if (const Impl::Call* call = impl_->Primary()) {
      set = call->Carrier();
    }
  }
  return set ? KindOf(set->State().active_kind) : LiveLinkKind::Unknown;
}

LiveLinkCounters LivePairLegs::ActiveLinkCounters() const {
  std::shared_ptr<mesh::LivePathSet> set;
  {
    std::lock_guard lock(impl_->mu);
    if (const Impl::Call* call = impl_->Primary()) {
      set = call->Carrier();
    }
  }
  if (!set) {
    return {};
  }
  // What the io lane published: never under the io lock, nor the legs' lock.
  const mesh::LivePathCounters counters = set->Counters();
  if (!counters.available) {
    return {};
  }
  return LiveLinkCounters{.available = true,
                          .link_id = counters.link_id,
                          .reliable_sent = counters.reliable_sent,
                          .retransmits = counters.retransmits,
                          .srtt_ms = counters.srtt_ms};
}

LiveLinkPhase LivePairLegs::LinkPhase(const LiveLinkId id) const {
  std::lock_guard lock(impl_->mu);
  const Impl::Call* call = impl_->FindByLeg(id);
  return call ? LiveBundlePhaseToLinkPhase(call->phase) : LiveLinkPhase::Closed;
}

LivePairSessionPhase LivePairLegs::Phase() const {
  std::lock_guard lock(impl_->mu);
  const Impl::Call* call = impl_->Primary();
  return call ? LiveBundlePhaseToSessionPhase(call->phase) : LivePairSessionPhase::Idle;
}

LiveBundlePhase LivePairLegs::BundlePhase(const LiveLinkId id) const {
  std::lock_guard lock(impl_->mu);
  const Impl::Call* call = impl_->FindByLeg(id);
  return call ? call->phase : LiveBundlePhase::Idle;
}

namespace {

/** The live set of leg `id`, or a refusal for `done`. */
std::shared_ptr<mesh::LivePathSet> LiveSetOf(LivePairLegs::LinkFinished& done,
                                             const std::shared_ptr<mesh::LivePathSet>& live) {
  if (!live && done) {
    done(Error(static_cast<int32_t>(LiveTransportErr::Closed), "call-media migrate: no live leg"));
  }
  return live;
}

} // namespace

void LivePairLegs::MigrateLinkToKind(const LiveLinkId id, const LiveLinkKind kind, LinkFinished done) {
  std::shared_ptr<mesh::LivePathSet> live;
  {
    std::lock_guard lock(impl_->mu);
    if (const Impl::Call* call = impl_->FindByLeg(id)) {
      live = call->live;
    }
  }
  if (auto set = LiveSetOf(done, live)) {
    set->MigrateTo(SpecForKind(kind), std::chrono::milliseconds(kLivePathMoveWithinMs),
                   [done = std::move(done)](mesh::LivePathRoe moved) {
                     if (done) {
                       done(MoveResult(moved));
                     }
                   });
  }
}

void LivePairLegs::MigrateLink(const LiveLinkId id, const pp::amp::LinkHandle link, LinkFinished done) {
  std::shared_ptr<mesh::LivePathSet> live;
  {
    std::lock_guard lock(impl_->mu);
    if (const Impl::Call* call = impl_->FindByLeg(id)) {
      live = call->live;
    }
  }
  if (auto set = LiveSetOf(done, live)) {
    set->MigrateTo(link, [done = std::move(done)](mesh::LivePathRoe moved) {
      if (done) {
        done(MoveResult(moved));
      }
    });
  }
}

void LivePairLegs::AddStandbyLinkOfKind(const LiveLinkId id, const LiveLinkKind kind, LinkFinished done) {
  std::shared_ptr<mesh::LivePathSet> live;
  {
    std::lock_guard lock(impl_->mu);
    if (const Impl::Call* call = impl_->FindByLeg(id)) {
      live = call->live;
    }
  }
  if (auto set = LiveSetOf(done, live)) {
    set->AddStandby(SpecForKind(kind), std::chrono::milliseconds(kLivePathMoveWithinMs),
                    [done = std::move(done)](mesh::LivePathRoe added) {
                      if (done) {
                        done(MoveResult(added));
                      }
                    });
  }
}

LivePathState LivePairLegs::PathState(const LiveLinkId id) const {
  std::shared_ptr<mesh::LivePathSet> set;
  {
    std::lock_guard lock(impl_->mu);
    if (const Impl::Call* call = impl_->FindByLeg(id)) {
      set = call->Carrier();
    }
  }
  LivePathState state;
  if (!set) {
    return state;
  }
  const mesh::LivePathState paths = set->State();
  state.active_kind = KindOf(paths.active_kind);
  state.active_gen = paths.active_gen;
  state.candidate = paths.candidate;
  state.standby = paths.standby;
  state.standby_kind = KindOf(paths.standby_kind);
  state.reconnecting = paths.reconnecting;
  state.retiring = paths.retiring;
  return state;
}

void LivePairLegs::SetAutoMigrateToDirect(const bool enable) {
  std::vector<std::shared_ptr<mesh::LivePathSet>> live;
  {
    std::lock_guard lock(impl_->mu);
    impl_->auto_upgrade.store(enable, std::memory_order_relaxed);
    for (const auto& [_, call] : impl_->calls) {
      if (call->live) {
        live.push_back(call->live);
      }
    }
  }
  for (const auto& set : live) {
    set->SetAutoUpgrade(enable);
  }
}

Roe<void> LivePairLegs::SendMedia(const LiveLinkId id, const uint8_t channel, const std::vector<uint8_t>& payload,
                                  const uint32_t seq, const uint8_t mark, const uint64_t instance,
                                  const uint32_t capture_ts) {
  std::shared_ptr<mesh::LivePathSet> set;
  LivePairConnectParams params;
  std::shared_ptr<mesh::MediaFrameSendGuard> guard;
  uint64_t own_instance = 0;
  {
    std::lock_guard lock(impl_->mu);
    const Impl::Call* call = impl_->FindByLeg(id);
    if (!call || call->phase != LiveBundlePhase::MediaReady || !call->live) {
      return Error("amp call-media: not in media ready");
    }
    set = call->live;
    params = call->params;
    guard = call->send_guard;
    own_instance = call->own_instance;
  }
  // One media frame (A029 H2): the stream id is the sender's (0 on a 1:1 call: the instance tells the two ends' nonces
  // apart); the leg's send guard keeps every (channel, seq) once under an instance and epoch.
  mesh::MediaDataFrame frame;
  frame.channel_id = channel;
  frame.channel_type = mesh::MediaChannelTypeFor(channel);
  frame.seq = seq;
  frame.mark = mark;
  frame.instance = instance != 0 ? instance : own_instance;
  frame.capture_ts = capture_ts;
  if (!guard->Admit(frame.instance, params.media_epoch, channel, seq)) {
    return Error("amp call-media: a frame's seq did not move forward");
  }
  if (auto sealed = mesh::SealMediaFrame(params.media_key, params.frame_context, params.media_epoch, frame, payload);
      !sealed) {
    return sealed.error();
  }
  // Onto the active path from this thread: the paths post it to the lane, never waiting for its turn; past the frames
  // that may wait, refused.
  if (auto sent = set->Send(mesh::EncodeMediaDataFrame(frame)); !sent) {
    return Error(::pp::detail::AppendFrom("amp call-media: send", mesh::LivePathErrName(sent.error().GetCode()),
                                          sent.error().message));
  }
  return Roe<void>();
}

Roe<void> LivePairLegs::SendAudio(const LiveLinkId id, const std::vector<uint8_t>& opus_payload, const uint32_t seq,
                                  const uint8_t mark) {
  return SendMedia(id, mesh::kMediaChannelAudio, opus_payload, seq, mark);
}

Roe<void> LivePairLegs::SendData(const LiveLinkId id, const uint8_t channel, const uint16_t lifetime_ms,
                                 const std::vector<uint8_t>& message) {
  if (message.size() > kLiveDataMaxMessageBytes || lifetime_ms < kLiveDataMinLifetimeMs ||
      lifetime_ms > kLiveDataMaxLifetimeMs || channel > mesh::kMaxDataChannel) {
    return Error("amp call-media: a message over 4 KiB, a lifetime out of 1-60000 ms, or no such data channel");
  }
  std::shared_ptr<mesh::LivePathSet> set;
  LivePairConnectParams params;
  std::shared_ptr<mesh::MediaFrameSendGuard> guard;
  std::shared_ptr<LiveDataSender> sender;
  mesh::MediaDataFrame frame;
  {
    std::lock_guard lock(impl_->mu);
    const Impl::Call* call = impl_->FindByLeg(id);
    if (!call || call->phase != LiveBundlePhase::MediaReady || !call->live) {
      return Error("amp call-media: not in media ready");
    }
    set = call->live;
    params = call->params;
    guard = call->send_guard;
    sender = call->data_sender;
    frame.instance = call->data_instance;
    frame.channel_id = mesh::DataChannel(channel);
    // Numbered and admitted under the lock: the guard takes each channel's seqs in order.
    frame.seq = sender->NextSeq(channel);
    if (!guard->Admit(frame.instance, params.media_epoch, static_cast<uint8_t>(frame.channel_id), frame.seq)) {
      return Error("amp call-media: a data seq did not move forward");
    }
  }
  const int64_t now = impl_->clock.NowMs();
  frame.channel_type = mesh::MediaChannelTypeFor(frame.channel_id);
  frame.capture_ts = static_cast<uint32_t>(now);
  if (auto sealed = mesh::SealMediaFrame(params.media_key, params.frame_context, params.media_epoch, frame,
                                         EncodeLiveDataPayload(lifetime_ms, message));
      !sealed) {
    return sealed.error();
  }
  std::vector<uint8_t> bytes = mesh::EncodeMediaDataFrame(frame);
  sender->Keep(channel, frame.seq, lifetime_ms, bytes, now);
  if (auto sent = set->Send(std::move(bytes)); !sent) {
    return Error(::pp::detail::AppendFrom("amp call-media: send data", mesh::LivePathErrName(sent.error().GetCode()),
                                          sent.error().message)); // kept: the peer may still ask for it
  }
  return Roe<void>();
}

Roe<void> LivePairLegs::SendNote(const std::string& session_id, const std::vector<uint8_t>& note) {
  if (note.size() > kLiveNoteMaxBytes) {
    return Error("amp call-media: a note over 2 KiB");
  }
  std::shared_ptr<mesh::LivePathSet> set;
  LivePairConnectParams params;
  {
    std::lock_guard lock(impl_->mu);
    const Impl::Call* call = session_id.empty() ? nullptr : impl_->Find(session_id);
    if (!call || call->phase != LiveBundlePhase::MediaReady || !call->live) {
      return Error("amp call-media: not in media ready");
    }
    set = call->live;
    params = call->params;
  }
  // A fresh random instance per note: its nonce never meets a frame's (and the context differs anyway).
  mesh::MediaDataFrame frame;
  frame.instance = mesh::NewMediaSenderInstance();
  frame.seq = 1;
  frame.channel_id = mesh::DataChannel(0);
  frame.channel_type = mesh::MediaChannelTypeFor(frame.channel_id);
  if (auto sealed =
          mesh::SealMediaFrame(params.media_key, NoteContext(params.frame_context), params.media_epoch, frame, note);
      !sealed) {
    return sealed.error();
  }
  const std::vector<uint8_t> bytes = mesh::EncodeMediaDataFrame(frame);
  set->SendControl(Utf8Body(EncodeLiveNote(crypto::Base64Encode(bytes))));
  return Roe<void>();
}

Roe<void> LivePairLegs::AskData(const LiveLinkId id, const uint8_t channel, const std::vector<uint32_t>& seqs) {
  std::shared_ptr<mesh::LivePathSet> set;
  {
    std::lock_guard lock(impl_->mu);
    const Impl::Call* call = impl_->FindByLeg(id);
    if (!call || call->phase != LiveBundlePhase::MediaReady || !call->live) {
      return Error("amp call-media: not in media ready");
    }
    set = call->live;
  }
  set->SendControl(Utf8Body(EncodeLiveRepair(channel, seqs)));
  return Roe<void>();
}

void LivePairLegs::StepData(const LiveLinkId id) {
  std::shared_ptr<mesh::LivePathSet> set;
  std::shared_ptr<LiveDataSender> sender;
  {
    std::lock_guard lock(impl_->mu);
    const Impl::Call* call = impl_->FindByLeg(id);
    if (!call || call->phase != LiveBundlePhase::MediaReady || !call->live) {
      return;
    }
    set = call->live;
    sender = call->data_sender;
  }
  for (auto& frame : sender->TailResends(impl_->clock.NowMs())) {
    (void)set->Send(std::move(frame));
  }
}

std::optional<int64_t> LivePairLegs::DataDueInMs(const LiveLinkId id) const {
  std::shared_ptr<LiveDataSender> sender;
  {
    std::lock_guard lock(impl_->mu);
    const Impl::Call* call = impl_->FindByLeg(id);
    if (!call) {
      return std::nullopt;
    }
    sender = call->data_sender;
  }
  const auto due = sender ? sender->NextDueMs() : std::nullopt;
  return due ? std::optional<int64_t>(std::max<int64_t>(0, *due - impl_->clock.NowMs())) : std::nullopt;
}

mesh::LivePaths* LivePairLegs::PathsForTest() const {
  return impl_->stopped.load(std::memory_order_acquire) ? nullptr : impl_->paths.get();
}

void LivePairLegs::SetReconnectWindowForTest(const std::chrono::milliseconds window) {
  std::lock_guard lock(impl_->mu);
  impl_->reconnect_window = window;
}

} // namespace pp::live
