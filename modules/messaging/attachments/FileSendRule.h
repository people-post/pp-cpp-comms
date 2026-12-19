#pragma once

#include "core/crypto/RelayId.h"
#include "core/net/RelayStore.h"
#include "core/people/internal/AmpRelays.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <vector>
#include "messaging/types/Names.h"

namespace pp::messaging {

/** What the sender's rule reads of one account a file goes to: its newest card. */
struct FileReader {
  /** Every device of it reads reference version 2 and fetches by id (feature 0). */
  bool reads_v2 = false;
  /** Every device of it speaks the file ask (feature 1). */
  bool asks = false;
  DeliveryMode delivery = DeliveryMode::First;
  /** The node relays its card lists (`amp_relays`). */
  std::vector<RelayId> node_relays;
};

/** What a send of a file makes (projects/file-delivery DESIGN.md § The sender's rule). */
struct FileSendPlan {
  /** Reference version 2; false: version 1, exactly as today (no node). */
  bool version2 = false;
  /** The node relay the blob goes on; none: no node copy (`holders` empty). */
  std::optional<RelayId> holder;
  /** The HTTPS copy is made; false: the node alone. */
  bool https = true;
  /** When the holder's hold ends (Unix ms: content::FileHoldUntil of its usage); 0 without a holder. */
  int64_t hold_until = 0;

  bool operator==(const FileSendPlan&) const = default;
};

/** How long a relay's `reach` stands after it checked it: an hour. */
inline constexpr int64_t kStoreReachFreshMs = 60 * 60 * 1000;

struct FileSendFacts {
  /** The accounts the file goes to (the 1:1 peer, or the group's other members). */
  std::vector<FileReader> readers;
  /** Our own account reads version 2 (our other devices get sent copies). */
  bool own_reads_v2 = false;
  /** The node relays we hold a registration on, preferred first. */
  std::vector<RelayId> our_node_relays;
  /** `store-list`'s usage of one of them, on our link to it; none when it did not answer. Asked in order, as needed. */
  std::function<std::optional<StoreUsage>(const RelayId&)> usage;
  /** The sealed bytes' size. */
  uint64_t blob_length = 0;
  /** We have an HTTPS file store (the files relay). */
  bool has_https_store = true;
  int64_t now_ms = 0;
};

/**
 * The sender's rule: version 2 when every reader and our own account read it; then the first of our node relays that
 * every reader lists and that can hold the blob (CanHoldFile); then the node alone when every reader can ask for a lost
 * copy, is delivered `first` and the holder's reach is `direct` within the last hour — or we have no HTTPS store.
 * Otherwise the node and HTTPS.
 */
FileSendPlan PlanFileSend(const FileSendFacts& facts);

} // namespace pp::messaging
