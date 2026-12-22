#pragma once

#include "core/net/RelayStoreTransfer.h"
#include "core/net/RelayTransport.h"
#include "delivery/IRelayWatch.h"

#include <memory>
#include <string>
#include <vector>
#include "delivery/types/Names.h"

namespace pp::delivery {

/**
 * One node relay's call transport (kRelayTransportLane), which its holder cuts when the network goes: every call from
 * then on is refused (Unreachable) without reaching the network. A call already under way ends on its own deadline.
 */
class IRelayLink : public IRelayTransport {
public:
  /** Calls from now on reach nothing. Any thread. */
  virtual void Detach() = 0;
};

/**
 * Reaching node relays while the network is up, as our node relays' access needs it: a relay's calls and its mail
 * watch (kRelayTransportLane), its store's byte streams (kStoreChannelLane), and the relays a node's link names. A
 * relay is reached at its PeerId with the network's full reach and no disclosure gate (a relay's operator sees
 * addresses), at its address hints (RelayDialHints). Built by the binding on the running network at each attach and
 * dropped at detach; any thread.
 */
class IRelayLinks {
public:
  virtual ~IRelayLinks() = default;

  /** The relay at `relay_peer_id`, dialled at `hints` on the first call. */
  virtual std::shared_ptr<IRelayLink> Link(const std::string& relay_peer_id, std::vector<std::string> hints) = 0;
  /** Its store's byte streams (none: the network serves no store streams). */
  virtual std::shared_ptr<IStoreChannelOpener> StoreOpener(const std::string& relay_peer_id,
                                                           std::vector<std::string> hints) = 0;
  /** A watch for mail at the relay `options` names (not started). */
  virtual std::shared_ptr<IRelayWatch> Watch(RelayWatchOptions options) = 0;
  /**
   * The relays `peer_id` names (a node's link or claim code: PeerIds of the nodes holding its reservations, best
   * first): reaching the peer tries them after its addresses. Empty forgets them.
   */
  virtual void NameRelays(const std::string& peer_id, const std::vector<std::string>& relays) = 0;
};

} // namespace pp::delivery
