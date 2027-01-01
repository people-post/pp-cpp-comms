#include "messaging/attachments/FileSendRule.h"

#include "content/NodeRelayStore.h"
#include "delivery/types/StatedTime.h"

#include <algorithm>
#include "messaging/types/Names.h"

namespace pp::messaging {

namespace {

bool EveryReader(const std::vector<FileReader>& readers, const std::function<bool(const FileReader&)>& holds) {
  return std::all_of(readers.begin(), readers.end(), holds);
}

} // namespace

FileSendPlan PlanFileSend(const FileSendFacts& facts) {
  FileSendPlan plan;
  // 1. Version 2 only when every reader, and our own other devices, read it.
  if (!facts.own_reads_v2 || !EveryReader(facts.readers, [](const FileReader& r) { return r.reads_v2; })) {
    return plan;
  }
  plan.version2 = true;
  // 2. The holder: one of ours every reader lists (a reader reads there as a registered account), with room.
  std::optional<StoreUsage> holder_usage;
  for (const RelayId& relay : facts.our_node_relays) {
    const bool listed = EveryReader(facts.readers, [&relay](const FileReader& r) {
      return std::find(r.node_relays.begin(), r.node_relays.end(), relay) != r.node_relays.end();
    });
    if (!listed || !facts.usage) {
      continue;
    }
    auto usage = facts.usage(relay);
    if (usage && content::CanHoldFile(*usage, facts.blob_length)) {
      plan.holder = relay;
      plan.hold_until = content::FileHoldUntil(*usage, facts.now_ms);
      holder_usage = std::move(usage);
      break;
    }
  }
  if (!plan.holder) {
    return plan; // version 2 with the HTTPS copy alone
  }
  // 3. Node alone: a lost copy has a way back (the ask), readers take one relay, and the node answers from outside.
  // 4. With no HTTPS store, the node alone whenever there is a holder.
  const bool reach_direct = holder_usage->reach == "direct" && holder_usage->reach_checked_at > 0 &&
                            facts.now_ms - holder_usage->reach_checked_at <= kStoreReachFreshMs &&
                            holder_usage->reach_checked_at <= facts.now_ms + kStatedSkewMs;
  const bool alone = reach_direct && EveryReader(facts.readers, [](const FileReader& r) {
                       return r.asks && r.delivery == DeliveryMode::First;
                     });
  plan.https = facts.has_https_store && !alone;
  return plan;
}

} // namespace pp::messaging
