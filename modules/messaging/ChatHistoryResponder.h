#pragma once

#include "delivery/types/IPeerSessionStore.h"
#include "conversation/types/IThreadStore.h"
#include "conversation/types/ThreadTypes.h"

#include "common/Error.h"
#include "messaging/types/Names.h"

#include <functional>
#include <string>
#include <vector>

namespace pp::core {
class IPeerSigningKeyResolver;
} // namespace pp::core

namespace pp::messaging {

/** Chat-history responder — serve signed outbound envelopes from local thread.db. */
class ChatHistoryResponder {
public:
  using SignBytesFn = std::function<Roe<std::string>(const std::vector<uint8_t>& sign_bytes)>;

  /**
   * @param local_account_id Our Account ID: the stream the request must target, the E2E AAD and envelope sender.
   * @param local_device This device's PeerId: the served envelopes are its account copies.
   * @param sign_bytes Signs EnvelopeSigner::BuildSignBytes output with this device's key (raw; EnvelopeSigner::Sign
   *        types it).
   * @param own_card_at The `issued_at` of our newest account card, which the envelopes name (0: we hold none).
   * @param remote_peer_id The authenticated Amp peer the request came from: the request must be
   *        signed by its `requester_account_id` for this peer (PeerRequestAuth); that account's
   *        thread is served.
   */
  static Roe<ChatHistoryResponse> Serve(IThreadStore& store, IPeerSessionStore& psk_store,
                                        const ChatHistoryRequest& request, const std::string& local_account_id,
                                        const std::string& local_device, const SignBytesFn& sign_bytes,
                                        int64_t own_card_at, const std::string& remote_peer_id,
                                        IPeerSigningKeyResolver& signing_keys, int64_t now_ms);
};

} // namespace pp::messaging
