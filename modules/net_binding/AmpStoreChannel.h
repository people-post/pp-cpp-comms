#pragma once

#include "peer_rpc/PeerPort.h"

#include "core/net/RelayStoreTransfer.h"

#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include "net_binding/types/Names.h"

namespace pp::net_binding {

/**
 * The channel policy of the store's bytes protocol (`/pp/relay-store/1.0.0`, pp-specs contracts/relay/STORE.md § The
 * bytes): Amp's Bulk class, messages up to a chunk and its header. No read timeout of Amp's own: the transfer waits
 * `kStoreMessageTimeout` for each message and closes the channel itself.
 */
pp::amp::ChannelPolicy RelayStoreChannelPolicy();

/**
 * Opens `/pp/relay-store/1.0.0` channels to one node relay on a port of that protocol (NodeRelayAccess's), as a
 * service (PeerReach::Service: a relay's operator sees addresses). A channel that opened on a relayed link is closed at once and
 * reported as relayed: a blob's bytes move only on a direct or punched link (STORE.md § Only on a direct link).
 *
 * Each channel is blocking for its one transfer: Send and Close go to the io lane, Receive waits on the frames the
 * lane hands over. Worker threads only.
 */
class AmpStoreChannelOpener : public ::pp::core::IStoreChannelOpener {
public:
  /** `hints`: the relay's addresses, registered with the node once before the first open (RelayDialHints). */
  AmpStoreChannelOpener(std::shared_ptr<PeerPort> port, std::string relay_peer_id, std::vector<std::string> hints,
                        std::chrono::milliseconds open_within = std::chrono::milliseconds(15000));

  Roe<::pp::core::StoreChannelOpened> Open() override;

private:
  std::shared_ptr<PeerPort> port_;
  std::string relay_peer_id_;
  std::vector<std::string> hints_;
  std::once_flag hints_registered_;
  std::chrono::milliseconds open_within_;
};

} // namespace pp::net_binding
