#pragma once

#include "calls/LiveCall.h"
#include "calls/hub/CallMedia.h"

#include "common/Error.h"

#include <optional>
#include <string>
#include "calls/types/Names.h"

namespace pp::calls {

/**
 * What a call's 1:1 path asks the device (V057 2): queries only. What it tells the device — the
 * chrome changed, a media error, a key resend, an inbox sync, an inbound hello — goes up as
 * `DirectReport` events on the calls owner's queue. Implemented by CallDevice.
 */
class CallDirectPathQueries {
public:
  virtual ~CallDirectPathQueries() = default;
  /** The call as it lives on this device (peers, who placed it, open or ended); null if unknown. */
  virtual const LiveCall* LiveCallOf(const std::string& call_id) const = 0;
  /** The call's `CallMedia` (seat, the other path's state); null for a call not admitted here. */
  virtual CallMedia* CallMediaOf(const std::string& call_id) = 0;
  /** The call's first remote participant (a 1:1 call's peer). */
  virtual Roe<std::optional<std::string>> PeerIdentityForCall(const std::string& call_id) const = 0;
  /**
   * Map inbound call-media mesh PeerId → call-roster account identity.
   * Do not use PeerIdentityForCall for this — that returns an arbitrary remote and
   * mis-keys PreferLocal 1:1 audio onto another peer's SFU stream_id.
   */
  virtual Roe<std::optional<std::string>> RelayIdentityForMeshPeerId(const std::string& call_id,
                                                                     const std::string& peer_id) const = 0;
  /**
   * Map call-roster account: → mesh PeerId for dial/Ensure (Invite/Accept libp2p_peer_id /
   * contact PeerId). Empty if unknown — dial may still use account: alias when registered.
   */
  virtual Roe<std::optional<std::string>> MeshPeerIdForAccount(const std::string& account) const = 0;
  /**
   * V070 4: `peer_id` is a device of this device's own account (this one, or one the account lists): its leg is never
   * the callee's arrival. Default: none is.
   */
  virtual bool OwnAccountDevice(const std::string& call_id, const std::string& peer_id) const {
    (void)call_id;
    (void)peer_id;
    return false;
  }
  /**
   * V070 4: whether OwnAccountDevice knows the account's device list (a product wired it). Without it a PeerId the calls
   * have not mapped is never taken for the call's remote: it could be a device of our own account.
   */
  virtual bool KnowsOwnAccountDevices() const { return false; }
  /** V070 3: the CallAccept detail this device sent for `call_id` (sent again on the leg); none when it sent none. */
  virtual std::optional<std::string> AcceptSentForCall(const std::string& call_id) const {
    (void)call_id;
    return std::nullopt;
  }
};

} // namespace pp::calls
