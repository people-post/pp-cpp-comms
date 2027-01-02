#pragma once

#include "common/Error.h"
#include "conversation/types/ThreadRecordTypes.h"

#include <optional>
#include <string>
#include <vector>
#include "conversation/types/Names.h"

namespace pp::conversation {

class IThreadCatalog {
public:
  virtual ~IThreadCatalog() = default;

  virtual Roe<std::vector<Thread>> ListThreads() const = 0;
  virtual Roe<std::optional<Thread>> GetThread(const std::string& thread_id) const = 0;
  /**
   * Writes the chat's row whole, but never takes a listed chat back: one whose (`updated_at`, `last_sent_at`) is lower
   * than what is held was read before a newer message came, and leaves the chat's times and `preview` as they are.
   * `listed` stays once set.
   */
  virtual Roe<Thread> UpsertThread(const Thread& thread) = 0;
  /**
   * Deletes the chat with its rows. First, as a clear does: what WasMessageRemoved answers from is remembered, and a
   * private chat's floor rises with its digests; all stay (IThreadTranscript, IThreadSync::GetPeerSyncState).
   */
  virtual Roe<bool> DeleteThread(const std::string& thread_id) = 0;

  virtual Roe<std::optional<Thread>> FindDirectThread(const DirectChatTarget& target) const = 0;
  virtual Roe<Thread> FindOrCreateDirectThread(const DirectChatTarget& target,
                                               const std::string& participant_contact_id, const std::string& title) = 0;
  virtual Roe<std::optional<Thread>> FindGroupThread(const std::string& group_id) const = 0;
  virtual Roe<Thread> FindOrCreateGroupThread(const std::string& group_id, const std::string& title,
                                              const std::vector<std::string>& participant_contact_ids) = 0;
};

} // namespace pp::conversation
