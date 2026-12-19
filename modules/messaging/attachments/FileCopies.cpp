#include "messaging/attachments/FileCopies.h"

#include "common/Logger.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <utility>
#include "messaging/types/Names.h"

namespace pp::messaging {

namespace {

logging::Logger Log() {
  return logging::getLogger("AttachmentClient");
}

/** One node upload beside the HTTPS one: its result once it ended, or dropped (its hold released) if not waited for. */
struct NodeLeg {
  std::mutex mu;
  std::condition_variable ended;
  bool done = false;
  bool ok = false;
  bool abandoned = false;
  std::atomic<bool> stop{false};
};

/** The blob held whole at `store` until `until`: false on any failure (a refusal, a bad chunk, a stall, a cancel). */
bool PutOnNode(content::NodeRelayStore& store, const BlobTree& tree, const std::filesystem::path& path,
               const int64_t until, std::function<bool()> cancelled) {
  FileChunkSource source(path);
  StoreTransferControl control;
  control.cancelled = std::move(cancelled);
  auto put = store.Put(tree, source, until, control);
  if (!put) {
    Log().info << "attachment node upload failed bytes=" << tree.byte_length() << " reason=" << put.error().message;
    return false;
  }
  if (!put->complete) {
    Log().info << "attachment node upload not complete bytes=" << tree.byte_length()
               << " code=" << static_cast<int>(put->outcome.code) << " cancelled=" << (put->cancelled ? 1 : 0);
    return false;
  }
  return true;
}

} // namespace

FileCopiesResult UploadFileCopies(const FileSendPlan& plan, const BlobTree& tree,
                                  const std::filesystem::path& cipher_path, const std::vector<RelayId>& held,
                                  const std::function<Roe<RelayFileUpload>()>& https, const NodeCopyPorts& node,
                                  const std::function<bool()>& cancelled) {
  FileCopiesResult result;
  const std::function<bool()> stop_node = [cancelled, stopping = node.stopping]() {
    return (cancelled && cancelled()) || (stopping && stopping());
  };
  const auto https_copy = [&]() {
    auto uploaded = https ? https() : Roe<RelayFileUpload>(Error("No HTTPS file store"));
    if (uploaded) {
      result.https = std::move(*uploaded);
    } else {
      result.error = uploaded.error();
    }
  };
  if (!plan.version2 || !plan.holder) {
    https_copy();
    return result;
  }
  const RelayId holder = *plan.holder;
  if (std::find(held.begin(), held.end(), holder) != held.end()) {
    result.holders = {holder}; // held already (an earlier try): no upload again
    if (plan.https) {
      https_copy();
    }
    return result;
  }
  const std::shared_ptr<content::NodeRelayStore> store = node.store ? node.store(holder) : nullptr;
  if (!store) {
    Log().info << "attachment node relay not reachable now: HTTPS alone";
    https_copy();
    return result;
  }
  if (!plan.https) {
    if (PutOnNode(*store, tree, cipher_path, plan.hold_until, stop_node)) {
      result.holders = {holder};
      return result;
    }
    https_copy(); // the node alone failed: HTTPS at once
    return result;
  }
  auto leg = std::make_shared<NodeLeg>();
  auto run = [leg, store, tree, cipher_path, until = plan.hold_until, stop_node]() {
    const bool ok =
        PutOnNode(*store, tree, cipher_path, until, [leg, stop_node]() { return leg->stop.load() || stop_node(); });
    std::unique_lock lock(leg->mu);
    if (leg->abandoned) {
      lock.unlock();
      if (auto released = store->Release(tree.id()); !released) {
        Log().info << "attachment node hold left past its grace not released: " << released.error().message;
      }
      return;
    }
    leg->done = true;
    leg->ok = ok;
    lock.unlock();
    leg->ended.notify_all();
  };
  if (node.run_beside) {
    node.run_beside(std::move(run));
  } else {
    run();
  }
  const auto https_started = std::chrono::steady_clock::now();
  https_copy();
  const auto https_took =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - https_started);
  std::unique_lock lock(leg->mu);
  if (result.error) {
    leg->ended.wait(lock, [&leg]() { return leg->done; }); // the retry keeps a finished hold
  } else {
    leg->ended.wait_for(lock, std::max(node.min_grace, https_took / 4), [&leg]() { return leg->done; });
  }
  if (!leg->done) {
    leg->abandoned = true;
    leg->stop.store(true);
    Log().info << "attachment node upload past its grace: left out https_ms=" << https_took.count();
    return result;
  }
  if (leg->ok) {
    result.holders = {holder};
  }
  return result;
}

void ReleaseNodeHolds(const std::function<std::shared_ptr<content::NodeRelayStore>(const RelayId&)>& node_store,
                      const ContentRef& fields) {
  if (!fields.IsVersion2() || !node_store) {
    return;
  }
  for (const RelayId& holder : fields.holders) {
    const std::shared_ptr<content::NodeRelayStore> at = node_store(holder);
    if (auto released = at ? at->Release(fields.blob_id) : Roe<StoreOutcome>(Error("not reachable")); !released) {
      Log().info << "attachment node hold not released: " << released.error().message;
    } else if (!released->ok()) {
      Log().info << "attachment node hold not released: code=" << static_cast<int>(released->code);
    }
  }
}

} // namespace pp::messaging
