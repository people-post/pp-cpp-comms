#pragma once

#include "messaging/TransferWait.h"
#include "messaging/hub/RecordsNetwork.h"

#include "mesh/host/MeshHost.h"
#include "mesh/reachability/Reachability.h"
#include "mesh/types/AddressDisclosure.h"

#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include "messaging/types/Names.h"

namespace pp::messaging {

/**
 * What messaging reads of the network it rides, from the network's owner (the app's). Messaging never builds, starts or
 * stops the network: the profile session brings it up and takes it down (the hub says when, through its
 * HubLifecycleListener) and tells messaging when its transports attach and detach (ConversationsHub::AttachToMesh /
 * DetachFromMesh). Through this port the hub gets the records' network (BuildRecordsNetwork: its transports, a card's
 * reach to a device) and the registration's addresses, and answers the facade and the status bar as it always did
 * (reachability, the probe, the last start error, the link count). The mesh's owner (HubMeshOwner) is one.
 *
 * Set on the hub before Initialize; it outlives the hub. Any thread unless noted.
 */
class HubNetworkOwner : public TransferWait {
public:
  ~HubNetworkOwner() override = default;

  /**
   * The records' network on what this owner runs, over `stores` (they outlive it): built once, when messaging is
   * built, and owned by messaging from then on.
   */
  virtual std::unique_ptr<RecordsNetwork> BuildRecordsNetwork(RecordsNetwork::Stores stores) = 0;
  /** The network runs: from a start that succeeded to its release. */
  virtual bool Running() = 0;
  /**
   * The addresses a registration publishes for us now: none while the network does not run, or while who may learn our
   * address is narrower than everyone (the owner decides from its audience). Texts the hub passes on and never reads.
   */
  virtual std::vector<std::string> PublishedAddresses() = 0;
  /**
   * The running mesh, from a start that succeeded to its release (null otherwise).
   *
   * Deprecated: messaging reads Running() and PublishedAddresses(); the app reads its mesh owner's own. It leaves this
   * port with ConversationsHub::Mesh() in a later release (records-off-network R4).
   */
  virtual mesh::MeshHost* Host() = 0;
  /** Who may learn our address (the session decides, the owner publishes); outlives the mesh and messaging. */
  virtual const mesh::AddressDisclosureGate& AddressDisclosure() const = 0;
  /** The mesh's reachability as last measured (empty while no mesh runs). */
  virtual mesh::ReachabilitySnapshot Reachability() const = 0;
  /** Why the last mesh start failed (empty when it did not). For Network settings. */
  virtual std::string LastError() const = 0;
  /** Probe reachability again (the settings' Retest); `try_upnp` maps the port first. No-op while no mesh runs. */
  virtual void RunReachabilityProbe(bool try_upnp) = 0;
  /** Try a UPnP port mapping (inside a probe). No-op while no mesh runs. */
  virtual void TryUpnpPortMapping() = 0;
  /**
   * The mesh's link count as its io lane last published it (the status bar's traffic popover). Never takes the io lock.
   * 0 while no mesh runs.
   */
  virtual size_t LinkCount() const = 0;
  /**
   * The app's callback when reachability was measured again, or a Node's outbound-only state lasted (the banner).
   * Set and cleared on the UI thread; nullptr clears it. Run on the UI thread or the coordinator's tick; once a clear
   * returns it never runs again.
   */
  virtual void SetOnReachabilityUpdated(std::function<void()> callback) = 0;
};

} // namespace pp::messaging
