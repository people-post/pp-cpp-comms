#pragma once

#include "live/types/ILiveTransport.h"
#include "live/hub/LiveInboundReply.h"
#include "common/runtime/OwnerOutbox.h"
#include "common/Module.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include "live/types/Names.h"

namespace pp::live {

/** The device's doorway for inbound call media (V056). */
namespace doorway_event {

/** An inbound hello arrived (transport I/O). */
struct InboundHello {
  std::shared_ptr<LiveInboundReply> hello;
};

} // namespace doorway_event

using DoorwayEvent = std::variant<doorway_event::InboundHello>;

/** An inbound call-media hello the transport is asking us to accept. */
struct LiveInboundHello {
  std::string session_id;
  uint32_t media_epoch = 1;
  /** Dialer's mesh PeerId (the link it arrived on). */
  std::string peer_id;
};

/** What the product decides about inbound bundles. All run on the owner. */
struct LiveInboundPorts {
  /** Session exists and still wants media; false → reject the hello. */
  std::function<bool(const std::string& session_id)> session_open;
  /**
   * The session still takes a pair: false once its relay has it (seated, or a take on its way; LS009 change 7) — the
   * hello is refused, as one for a session no longer open. Unset: it does.
   */
  std::function<bool(const std::string& session_id)> takes_pair;
  /**
   * Whether the peer that dialed (`peer_key`, as the mesh authenticates it) may hold the session's key; false: the
   * hello is refused, as one with no key. Unset: any.
   */
  std::function<bool(const std::string& session_id, const std::string& peer_key)> may_take;
  /**
   * Epoch key for the hello, if stored (the invite carried it, LS009 change 2) and the product takes that epoch now;
   * none: the hello is refused.
   */
  std::function<std::optional<ByteVector>(const std::string& session_id, uint32_t epoch)> load_key;
  /** The product's seal context for the session's pair frames (calls: CallMediaPairContext); empty: none (rejected). */
  std::function<std::string(const std::string& session_id)> frame_context;
  /**
   * This end's pair policy is relay only (calls: LivePathPolicy::relay_only): the accepted leg's paths are all relayed,
   * whatever reach the peer dialed with (LivePairConnectParams::relay_only). Unset: no.
   */
  std::function<bool(const std::string& session_id)> relay_only;
  /** Bundle accepted (key found): the call's 1:1 path takes it and returns its callbacks. */
  std::function<LivePairCallbacks(const LiveInboundHello& hello)> on_accepted;
};

/**
 * The device's doorway for inbound 1:1 call media (V056, device level): it owns the transport's
 * inbound handler and hands each hello to the call it names. A hello is answered at once: accepted when
 * its session is open and its epoch key stored, else refused (the key rides the invite, LS009 change 2;
 * a refused offerer tries again). Holds no call of its own: a call id only names where a hello goes.
 *
 * Threading: passive, on the owner (`kMediaSessionsOwner`; LiveDevice holds it, the product drives it). Hellos come
 * back through its outbox as `DoorwayEvent`s, handled by `Handle`.
 */
class LiveDoorway : public Module {
public:
  explicit LiveDoorway(ILiveTransport& transport);
  ~LiveDoorway() override;
  LiveDoorway(const LiveDoorway&) = delete;
  LiveDoorway& operator=(const LiveDoorway&) = delete;

  /** Where its events go; installs the inbound handler once the ports are set too. */
  void SetOutbox(OwnerOutbox<DoorwayEvent> outbox);
  /** The inbound decisions; the handler is installed once the outbox is bound too. */
  void SetPorts(LiveInboundPorts ports);
  /** One of its own events, back on the owner. */
  void Handle(DoorwayEvent& event);
  /** Drop the inbound handler (late hellos NACK at the transport). */
  void Shutdown();

private:
  void InstallHandler();
  void OnHello(std::shared_ptr<LiveInboundReply> hello);
  /** Fills params.media_key when the epoch key is stored. */
  bool TryLoadKey(LivePairConnectParams& params) const;
  void Accept(LiveInboundReply& reply);

  ILiveTransport& transport_;
  OwnerOutbox<DoorwayEvent> outbox_;
  LiveInboundPorts ports_;
  bool ports_set_ = false;
  bool installed_ = false;
  std::atomic<bool> shut_down_{false};
};

} // namespace pp::live
