#pragma once

#include "common/Error.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>
#include "conversation/types/Names.h"

namespace pp::conversation {

/**
 * A message of ours that one device of its recipient did not get, while the message itself went out. The message is in
 * the chat. Which row it is: the account, the device and the message id. `sent_at` only orders and ends it.
 */
struct OwedCopy {
  /** The recipient: the other person of a 1:1 chat, or one member of a group. */
  std::string account_id;
  /** Its device (a PeerId). */
  std::string device;
  /** The group the message is in; empty: the 1:1 chat with the account. */
  std::string group_id;
  std::string message_id;
  /** When the message was sent (its own time, ms). */
  int64_t sent_at = 0;
};

/** At most this many for one device: the newest. */
inline constexpr size_t kMaxOwedToDevice = 50;
/**
 * And at most this many in all: the newest. How many devices an account has, and whether a relay knows it, is for others
 * to say, so the rows have a bound of our own. It holds the whole of 40 devices, in a few hundred kilobytes of ids.
 */
inline constexpr size_t kMaxOwedCopies = 2000;
/** And none older: the retention the contract shows for a mailbox (pp-specs contracts/relay/NODE_RELAY_RECORDS.md). */
inline constexpr int64_t kOwedCopyKeptMs = 7LL * 24 * 60 * 60 * 1000;

/**
 * Where a device keeps which messages of its own a recipient's devices are still owed. Ids alone, no text: plaintext
 * like the roster. The app's storage keeps it (it outlives a restart); tests use an in-memory one.
 */
class IOwedCopyStore {
public:
  virtual ~IOwedCopyStore() = default;

  /**
   * Keeps `copy`; a row kept already (its account, device and message id) stays as it is. In the same step, of that
   * device all but the newest kMaxOwedToDevice go, then of all rows all but the newest kMaxOwedCopies. Newest by
   * `sent_at`, then by message id, account and device. An empty account, device or message id is an error, and nothing
   * is kept.
   */
  virtual Roe<void> Put(const OwedCopy& copy) const = 0;
  /** What `account_id`'s devices are owed, in every chat, oldest first (then by message id and device). */
  virtual Roe<std::vector<OwedCopy>> ListFor(const std::string& account_id) const = 0;
  /** The accounts with rows, each once. */
  virtual Roe<std::vector<std::string>> ListAccounts() const = 0;
  /** That device has it, or never will: the row of its account, device and message id goes. */
  virtual Roe<void> Forget(const OwedCopy& copy) const = 0;
  /** Every one sent before `before_ms`. */
  virtual Roe<void> ForgetBefore(int64_t before_ms) const = 0;
};

} // namespace pp::conversation
