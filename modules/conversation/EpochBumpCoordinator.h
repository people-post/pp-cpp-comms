#pragma once

#include "conversation/types/IThreadStore.h"

#include "common/Error.h"

#include <string>
#include "conversation/types/Names.h"

namespace pp::conversation {

/** Local epoch bump and compromised resolution (the conversation's thread-bound key state). */
class EpochBumpCoordinator {
public:
  explicit EpochBumpCoordinator(IThreadStore& store);

  /**
   * Epoch-only bump — Start new secure chat without PSK rotation. The other side follows on our first message at the new
   * epoch (ThreadReceivePipeline). Refused at the last epoch.
   */
  Roe<uint32_t> StartNewSecureChat(const std::string& thread_id);

  /** User picks pause only; keeps sync_state=compromised with user_resolution. */
  Roe<void> PauseOnly(const std::string& thread_id);

private:
  IThreadStore& store_;
};

} // namespace pp::conversation
