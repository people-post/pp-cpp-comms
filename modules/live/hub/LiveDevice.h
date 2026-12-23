#pragma once

#include "live/types/ILiveTransport.h"
#include "live/hub/LiveDoorway.h"
#include "live/hub/LiveSendPort.h"
#include "live/LiveMediaClaim.h"
#include "live/LiveReachSignals.h"
#include "mesh/media_plane/MediaRelayAttach.h"

#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include "live/types/Names.h"

namespace pp::live {

/** The mesh's relay client as a session's seat and frames reach it, published whole (DESIGN § Threads rule 2). */
struct LiveRelayView {
  /** The relay client and the mesh objects an attach goes through (null relay: the mesh has none now). */
  mesh::MediaRelayAttachPorts ports;
  /** Frames to the client (null: no client); closed before the client goes. */
  std::shared_ptr<LiveSendPort> send;
};

/**
 * This device's side of every live session (live-sessions S3, DESIGN § Components; LS006): what is one per device and
 * never a "current session" — the media seat (`LiveMediaClaim`: one session has the media, V036 / V055 3), the pair
 * doorway (`LiveDoorway`: an inbound pair hello answered at once, handed to the session it names), the mesh's one
 * relay client (L013) as a published view with its send port, and what peers said of themselves in a product's
 * signalling (`LivePeerCaps`: who serves as a media relay, V030). The app's session builds it and lends it to the products'
 * runners (calls today, broadcast in S6); a product's stack built without one (tests, probes) builds its own.
 *
 * Passive (LS006): it never posts, schedules or waits; the runner that holds it drives it, on the owner
 * (`kMediaSessionsOwner`). `Relay()` is safe from any thread (it reads the published view).
 */
class LiveDevice {
public:
  LiveDevice();
  LiveDevice(const LiveDevice&) = delete;
  LiveDevice& operator=(const LiveDevice&) = delete;

  // --- The media seat ---------------------------------------------------------------------------
  LiveMediaClaim& Seat() { return *seat_; }
  const LiveMediaClaim& Seat() const { return *seat_; }

  // --- The pair doorway -------------------------------------------------------------------------
  /**
   * A doorway on `transport` (the pair transport now), replacing the one before. The product sets its outbox and
   * ports.
   */
  LiveDoorway& BuildDoorway(ILiveTransport& transport);
  /** The doorway now (null: none, the pair transport is gone). */
  LiveDoorway* Doorway() const { return doorway_.get(); }
  /** The pair transport goes: its doorway goes with it. */
  void DropDoorway() { doorway_.reset(); }

  // --- The relay client -------------------------------------------------------------------------
  /**
   * The mesh's relay client now (L015's order: the old client's port closes first — a frame on its way is waited out,
   * none reaches it after — then the new view is published with a port onto the new client).
   */
  void SetRelay(const mesh::MediaRelayAttachPorts& ports);
  /** The relay view now (any thread). */
  std::shared_ptr<const LiveRelayView> Relay() const;

  // --- What peers said of themselves ------------------------------------------------------------
  /**
   * What `peer_id` said of itself in a product's signalling (an invite, an answer, a caps update; calls-through-live
   * C2), the latest word kept. True when it is newly known as a media relay (a pick waiting for one may go on).
   */
  bool NotePeerCaps(const std::string& peer_id, const LivePeerCaps& caps);
  /** `peer_id` said it serves as a media relay. */
  bool PeerIsMediaRelay(const std::string& peer_id) const;
  /** Every peer that said it serves as a media relay, by peer id. */
  std::vector<std::string> MediaRelayPeers() const;

  /**
   * The product that held it let go (its stack was released): a fresh seat, no doorway, the relay's port closed, no
   * relay and no peer's word — as a newly built device, for the next one.
   */
  void Reset();

private:
  std::unique_ptr<LiveMediaClaim> seat_ = std::make_unique<LiveMediaClaim>();
  std::unique_ptr<LiveDoorway> doorway_;
  mutable std::mutex relay_mu_;
  std::shared_ptr<const LiveRelayView> relay_;
  std::map<std::string, LivePeerCaps> peer_caps_;
};

} // namespace pp::live
