#pragma once

#include "conversation/types/IThreadCatalog.h"
#include "conversation/types/IThreadMemory.h"
#include "conversation/types/IThreadSync.h"
#include "conversation/types/IThreadTranscript.h"

#include <optional>
#include <string>
#include "conversation/types/Names.h"

namespace pp::conversation {

/** Full thread store seam — prefers role ports (catalog/transcript/memory/sync) at call sites. */
class IThreadStore : public IThreadCatalog, public IThreadTranscript, public IThreadMemory, public IThreadSync {
public:
  ~IThreadStore() override = default;
  virtual void Flush() = 0;

  /** IThreadKeyState: the thread's peer and channel, from its catalog row. */
  Roe<std::optional<ThreadChatTarget>> GetThreadChatTarget(const std::string& thread_id) const override {
    auto thread = GetThread(thread_id);
    if (!thread) {
      return thread.error();
    }
    if (!thread->has_value()) {
      return std::optional<ThreadChatTarget>();
    }
    return std::optional<ThreadChatTarget>(
        ThreadChatTarget{(*thread)->kind == ThreadKind::Direct, DirectChatTargetOf(**thread)});
  }
};

} // namespace pp::conversation
