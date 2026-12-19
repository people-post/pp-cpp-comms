#pragma once

#include "messaging/attachments/FileSendRule.h"

#include "content/NodeRelayStore.h"
#include "content/types/ContentRef.h"
#include "core/crypto/RelayId.h"
#include "core/crypto/blob/BlobId.h"
#include "core/net/BlobClient.h"

#include "common/Error.h"

#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <vector>
#include "messaging/types/Names.h"

namespace pp::messaging {

/** How a send reaches a node relay's store. */
struct NodeCopyPorts {
  /** The store of a node relay we hold a registration on, for our account; null when it cannot be reached now. */
  std::function<std::shared_ptr<content::NodeRelayStore>(const RelayId&)> store;
  /** Runs a node upload beside the HTTPS one, on a thread of its own (both block). None: one after the other. */
  std::function<void(std::function<void()>)> run_beside;
  /** True once the app stops: a node upload ends at its next message. */
  std::function<bool()> stopping;
  /** The least time a node upload still running gets once the HTTPS upload ended (tests shorten it). */
  std::chrono::milliseconds min_grace{5000};
};

/** What a send's copies came to. */
struct FileCopiesResult {
  /** The HTTPS copy, when one was made. */
  std::optional<RelayFileUpload> https;
  /** The node relays that hold the blob for this send: the plan's holder, once its upload ended in time. */
  std::vector<RelayId> holders;
  /** Why the message cannot go now (the HTTPS copy failed); a node hold made meanwhile is still in `holders`. */
  std::optional<Error> error;
};

/**
 * Blocking. Makes the copies `plan` says of the sealed file at `cipher_path` (projects/file-delivery DESIGN.md §
 * Uploads). Version 1, or no holder: the HTTPS copy (`https`). Node alone: the node's upload; its failure falls to
 * HTTPS. Node and HTTPS: side by side; the node's upload counts if it ended by the HTTPS end plus max(`min_grace`,
 * a quarter of the HTTPS upload's time), else it is stopped, its hold released and the node left out. A failed HTTPS
 * copy waits for the node's upload, so a finished hold is kept for the retry. A holder already in `held` (a resumed
 * send) is not uploaded to again. `cancelled` stops the node's upload too.
 */
FileCopiesResult UploadFileCopies(const FileSendPlan& plan, const BlobTree& tree,
                                  const std::filesystem::path& cipher_path, const std::vector<RelayId>& held,
                                  const std::function<Roe<RelayFileUpload>()>& https, const NodeCopyPorts& node,
                                  const std::function<bool()>& cancelled);

/**
 * Ends our holds on a version 2 reference's blob at each of its `holders`, by `blob_id` (projects/file-delivery FD010:
 * a cancelled send, a copy no message will point at, a delete for everyone, the quota recovery). A holder not reachable
 * keeps the hold until it ends. Version 1: nothing. Blocking.
 */
void ReleaseNodeHolds(const std::function<std::shared_ptr<content::NodeRelayStore>(const RelayId&)>& node_store,
                      const ContentRef& fields);

} // namespace pp::messaging
