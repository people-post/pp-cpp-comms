#pragma once

#include "common/Error.h"
#include "common/Module.h"
#include "live/hub/LiveDevice.h"
#include "live/hub/LiveDoorway.h"
#include "live/hub/LiveNoMediaEngine.h"
#include "live/types/ILiveTransport.h"
#include "media/types/IMediaSessionEngine.h"

#include <map>
#include <memory>
#include <string>
#include "live/types/Names.h"

namespace pp::mesh {
class MeshConnectivity;
class MeshHost;
} // namespace pp::mesh

namespace pp::live {

class LivePathsTransport;

/**
 * What every live product builds once per device (live-products LP001; composition): the engine its sessions take,
 * this device's live side (`LiveDevice`: the media seat, the pair doorway, the relay client), the pair transport on the
 * mesh's live paths, and the doorway's routing — each product registers the namespace its session ids carry
 * (calls: `call:`), and a pair hello goes to the product whose namespace names its session.
 *
 * The engine is lent: a product with audio and video lends its media engine's session port; a product whose sessions
 * are data only lends none, and its sessions take `LiveNoMediaEngine` (no capture, no playout, no devices).
 *
 * Passive (LS006): on the owner (`kMediaSessionsOwner`), driven by the product's runner, which also drives the
 * doorway's events (`BuildDoorway` takes its outbox).
 */
class LiveHost : public Module {
public:
  struct Deps {
    /** The media engine's session port, lent (it outlives the host); null: the sessions carry data only. */
    IMediaSessionEngine* engine = nullptr;
  };

  explicit LiveHost(Deps deps);
  ~LiveHost() override;
  LiveHost(const LiveHost&) = delete;
  LiveHost& operator=(const LiveHost&) = delete;

  /** What a session takes for its media: the lent engine, or the no-media one. */
  IMediaSessionEngine& SessionEngine() { return deps_.engine ? *deps_.engine : no_media_; }
  /** Whether a media engine was lent (false: the sessions carry data only). */
  bool HasMedia() const { return deps_.engine != nullptr; }

  // --- This device's live side -------------------------------------------------------------------
  /**
   * The device the sessions use from now: lent by the app (LS006; it outlives the host), or null for one the host
   * builds. The one before is let go first (ReleaseDevice).
   */
  void UseDevice(LiveDevice* lent);
  /** The device now (UseDevice first). */
  LiveDevice& Device() { return *device_; }
  bool HasDevice() const { return device_ != nullptr; }
  /** The product let go: a lent device is reset as new for the next one (its seat, doorway and relay were ours). */
  void ReleaseDevice();

  // --- The pair transport ------------------------------------------------------------------------
  /**
   * The mesh started: the pair transport on its live paths (the connectivity's port, timed on a monotonic clock; the
   * legs post and time on Amp's lane), started. False: no transport (no Amp, or the connectivity not wired).
   */
  bool StartTransport(mesh::MeshHost& mesh, mesh::MeshConnectivity& connectivity);
  /** The pair transport now (a test's stands in when bound); null: none. */
  ILiveTransport* Transport();
  /** Tests: stand in for the pair transport (non-owning; null: back to the host's own). */
  void BindTestTransport(ILiveTransport* transport) { test_transport_ = transport; }
  /** Before the mesh stops: its inbound handler dropped, stopped. */
  void StopTransport();
  /** Every pair leg let go (the mesh's media is detached). */
  void DetachTransport();
  /** After the mesh stopped: the transport goes. */
  void ReleaseTransport();

  // --- The doorway's routing ---------------------------------------------------------------------
  /**
   * The answers for the pair hellos whose session id starts with `ns` (a product's namespace, e.g. `call:`). Refused
   * when `ns` is empty, or is, starts or is started by a namespace registered already: one product per session id.
   */
  Roe<void> Register(const std::string& ns, LiveInboundPorts ports);
  void Unregister(const std::string& ns);
  /**
   * The doorway on `transport` (LiveDevice's, replacing the one before), its events through `outbox` (the product's
   * runner hands each back to `Device().Doorway()->Handle`), answering by the registrations: a hello for a session in
   * no registered namespace is refused, as one for no open session.
   */
  LiveDoorway& BuildDoorway(ILiveTransport& transport, OwnerOutbox<DoorwayEvent> outbox);

private:
  /** The registration whose namespace `session_id` is in; null: none. */
  const LiveInboundPorts* PortsFor(const std::string& session_id) const;
  LiveInboundPorts RoutedPorts();

  Deps deps_;
  LiveNoMediaEngine no_media_;
  std::unique_ptr<LiveDevice> own_device_;
  LiveDevice* device_ = nullptr;
  std::unique_ptr<LivePathsTransport> transport_;
  ILiveTransport* test_transport_ = nullptr;
  std::map<std::string, LiveInboundPorts> namespaces_;
};

} // namespace pp::live
