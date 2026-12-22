#pragma once

#include "messaging/TransferWait.h"
#include "messaging/hub/RecordsNetwork.h"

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
 * reach to a device), whether it runs, and the registration's addresses. The network's own state (reachability, the
 * probe, the last start error, the link count) is the app's to read from its owner, never through messaging
 * (records-off-network R4). The mesh's owner (HubMeshOwner) is one.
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
};

} // namespace pp::messaging
