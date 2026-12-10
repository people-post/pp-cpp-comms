#pragma once

#include "common/Error.h"

#include <cstdint>
#include <string>
#include "delivery/types/Names.h"

namespace pp::delivery {

/**
 * A thread's chat target as delivery uses it: the numbering of our sends, the sender seq and the session epoch a send
 * goes out under (a thread id is local; the session is the peer's). The thread's key state — the session it is under,
 * its epoch moved with the key — is the conversation's (IThreadKeyState, which extends this); the app's thread store
 * fills both, a direct thread and its account-level session being one row.
 */
class IChatTargets {
public:
  virtual ~IChatTargets() = default;

  virtual Roe<uint64_t> AllocateSenderSeq(const std::string& thread_id) = 0;
  virtual Roe<uint32_t> GetChatTargetSessionEpoch(const std::string& thread_id) const = 0;
};

} // namespace pp::delivery
