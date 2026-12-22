#pragma once

#include "core/people/AccountCardRequest.h"
#include "delivery/types/Lane.h"

#include "common/Error.h"

#include <functional>
#include <string>
#include "delivery/types/Names.h"

namespace pp::delivery {

/**
 * Account cards between devices, in records' words: fetch a device's account card, and answer such asks with ours.
 * The network binding implements it; who may have our card is the answer's business, not the port's.
 */
class IAccountCardExchange {
public:
  /** The card exchange rides with the chat's envelopes. */
  static constexpr Lane kLane = Lane::Messages;

  /** What to answer `request` from the device `remote_peer_id` (the link's authenticated PeerId). Worker thread. */
  using Answer = std::function<AccountCardReply(const AccountCardRequest& request, const std::string& remote_peer_id)>;

  virtual ~IAccountCardExchange() = default;
  /** How asks are answered from now on. */
  virtual void SetAnswer(Answer answer) = 0;
  /** Ask device `peer_id` for a card; `on_done` once, on a worker thread. */
  virtual void FetchAsync(const std::string& peer_id, const AccountCardRequest& request,
                          std::function<void(Roe<AccountCardReply>)> on_done) = 0;
};

} // namespace pp::delivery
