#include "live/hub/LiveDoorway.h"

#include "common/runtime/AppRuntime.h"
#include "common/LogText.h"
#include "live/types/MediaSessionsOwner.h"

#include <type_traits>
#include <utility>
#include <variant>
#include "live/types/Names.h"

namespace pp::live {

LiveDoorway::LiveDoorway(ILiveTransport& transport) : transport_(transport) {
  redirectLogger("CallMediaDoorway");
}

LiveDoorway::~LiveDoorway() {
  shut_down_.store(true, std::memory_order_release);
  // Do not ClearInboundHandler here: a replacement may already have installed its own. Ours holds no
  // pointer to us — a late hello reaches a dropped outbox and is NACKed (the offerer retries).
}

void LiveDoorway::SetOutbox(OwnerOutbox<DoorwayEvent> outbox) {
  outbox_ = std::move(outbox);
  InstallHandler();
}

void LiveDoorway::SetPorts(LiveInboundPorts ports) {
  ports_ = std::move(ports);
  ports_set_ = true;
  InstallHandler();
}

void LiveDoorway::Handle(DoorwayEvent& event) {
  std::visit(
      [this](auto& e) {
        using E = std::decay_t<decltype(e)>;
        if constexpr (std::is_same_v<E, doorway_event::InboundHello>) {
          OnHello(std::move(e.hello));
        } else {
          static_assert(!sizeof(E), "handle every DoorwayEvent");
        }
      },
      event);
}

void LiveDoorway::Shutdown() {
  shut_down_.store(true, std::memory_order_release);
  if (installed_) {
    transport_.ClearInboundHandler();
    installed_ = false;
  }
}

void LiveDoorway::InstallHandler() {
  if (!ports_set_ || !outbox_.IsBound() || shut_down_.load(std::memory_order_acquire)) {
    return; // both ports and the outbox are needed; the later of the two installs
  }
  // Called on the transport's IO hop: hand the hello over as an event and return. The handler holds
  // only the outbox — never this doorway.
  transport_.SetInboundHandler([outbox = outbox_](LivePairConnectParams params, LiveInboundAnswer answer) {
    outbox.Emit(doorway_event::InboundHello{std::make_shared<LiveInboundReply>(std::move(params), std::move(answer))});
  });
  installed_ = true;
}

void LiveDoorway::OnHello(std::shared_ptr<LiveInboundReply> hello) {
  PP_ASSERT_ON_OWNER(kMediaSessionsOwner);
  LivePairConnectParams& params = hello->Params();
  log().info << "Inbound hello call_id=" << pp::logging::LogId(params.session_id) << " epoch=" << params.media_epoch
             << " peer=" << (params.peer_key.empty() ? "(empty)" : params.peer_key);
  if (shut_down_.load(std::memory_order_acquire) || !ports_.session_open || !ports_.session_open(params.session_id)) {
    log().warning << "Inbound rejected: no open session call_id=" << pp::logging::LogId(params.session_id);
    hello->Reject();
    return;
  }
  if (ports_.takes_pair && !ports_.takes_pair(params.session_id)) {
    log().info << "Inbound rejected: the session's relay has it call_id=" << pp::logging::LogId(params.session_id);
    hello->Reject();
    return;
  }
  if (ports_.may_take && !ports_.may_take(params.session_id, params.peer_key)) {
    log().info << "Inbound rejected: the peer may not hold the session's key call_id="
               << pp::logging::LogId(params.session_id);
    hello->Reject();
    return;
  }
  if (!TryLoadKey(params)) {
    // The key rides the invite (LS009 change 2): none stored, none coming. The offerer tries again.
    log().warning << "Inbound rejected: no media key call_id=" << pp::logging::LogId(params.session_id)
                  << " epoch=" << params.media_epoch;
    hello->Reject();
    return;
  }
  Accept(*hello);
}

bool LiveDoorway::TryLoadKey(LivePairConnectParams& params) const {
  if (!ports_.load_key) {
    return false;
  }
  if (auto key = ports_.load_key(params.session_id, params.media_epoch)) {
    params.media_key = std::move(*key);
    params.frame_context = ports_.frame_context ? ports_.frame_context(params.session_id) : std::string();
    params.relay_only = ports_.relay_only && ports_.relay_only(params.session_id);
    return true;
  }
  return false;
}

void LiveDoorway::Accept(LiveInboundReply& reply) {
  LivePairCallbacks cbs;
  if (ports_.on_accepted) {
    const LivePairConnectParams& params = reply.Params();
    LiveInboundHello hello;
    hello.session_id = params.session_id;
    hello.media_epoch = params.media_epoch;
    hello.peer_id = params.peer_key;
    cbs = ports_.on_accepted(hello);
  }
  reply.Accept(std::move(cbs));
}

} // namespace pp::live
