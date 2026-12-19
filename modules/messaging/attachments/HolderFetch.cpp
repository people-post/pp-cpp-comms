#include "messaging/attachments/HolderFetch.h"

#include "common/Logger.h"

#include <atomic>
#include <utility>
#include "messaging/types/Names.h"

namespace pp::messaging {

Roe<std::vector<uint8_t>> FetchFromHolders(const ContentRef& fields, const NodeStoreLookup& stores,
                                           const std::function<bool(uint64_t done, uint64_t total)>& progress) {
  if (!fields.IsVersion2() || fields.holders.empty() || !stores) {
    return Error("No node holds this file");
  }
  content::MemoryChunkSink sink;
  StoreGetOptions options{.expected_length = fields.blob_length};
  auto stopped = std::make_shared<std::atomic<bool>>(false);
  StoreTransferControl control;
  control.progress = [progress, stopped, total = fields.blob_length](const uint64_t done, const uint64_t chunks) {
    if (progress && chunks > 0 && !progress(total * done / chunks, total)) {
      stopped->store(true);
    }
  };
  control.cancelled = [stopped]() { return stopped->load(); };
  Error last("No node holds this file");
  for (const RelayId& holder : fields.holders) {
    if (stopped->load()) {
      return Error("Attachment fetch cancelled");
    }
    const std::shared_ptr<content::NodeRelayStore> store = stores(holder);
    if (!store) {
      last = Error("A node holding the file is not reachable");
      continue;
    }
    auto got = store->Get(fields.blob_id, sink, options, control);
    if (!got) {
      last = got.error();
    } else if (got->complete()) {
      return sink.Take();
    } else {
      last = Error("node get ended code=" + std::to_string(static_cast<int>(got->outcome.code)));
      if (!got->have.empty()) {
        options.have = got->have; // checked chunks: the next holder sends only the rest
      }
    }
    logging::getLogger("AttachmentFetch").info << "attachment node holder failed, next: " << last.message;
  }
  return last;
}

} // namespace pp::messaging
