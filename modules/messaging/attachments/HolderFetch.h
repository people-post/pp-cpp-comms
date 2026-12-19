#pragma once

#include "content/NodeRelayStore.h"
#include "content/types/ContentRef.h"
#include "core/crypto/RelayId.h"

#include "common/Error.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <vector>
#include "messaging/types/Names.h"

namespace pp::messaging {

/** The store of one of our node relays for our account; null when it cannot be reached now (any thread). */
using NodeStoreLookup = std::function<std::shared_ptr<content::NodeRelayStore>(const RelayId&)>;

/**
 * The holders' step of the fetch ladder (projects/file-delivery DESIGN.md § The fetch ladder): each of a version 2
 * reference's `holders` in order, as our account (a signed get), on a direct or punched link only (a relayed one is
 * tried once more on a new link, then the next holder). The relay's length must be `blob_length`; each chunk is checked
 * against `blob_id` as it arrives, and the chunks checked so far are kept for the next holder (a damaged chunk, a bad
 * one, a stall or a refusal moves on). The whole blob, or the last holder's failure. Blocking: a worker.
 *
 * `progress` (bytes, of `blob_length`) answers false to stop.
 */
Roe<std::vector<uint8_t>> FetchFromHolders(const ContentRef& fields, const NodeStoreLookup& stores,
                                           const std::function<bool(uint64_t done, uint64_t total)>& progress = {});

} // namespace pp::messaging
