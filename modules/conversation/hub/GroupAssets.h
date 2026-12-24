#pragma once

#include "content/NodeRelayStore.h"
#include "content/SealedPicture.h"
#include "conversation/GroupPicture.h"
#include "conversation/hub/GroupMembershipWorkflow.h"
#include "conversation/types/IGroupAssetStore.h"

#include "common/Error.h"
#include "common/Module.h"

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>
#include "conversation/types/Names.h"

namespace pp::conversation {

/**
 * The bytes of what a group's entries name (projects/group-chat G024 9–11; by group and slot, G025 6): the picture, the
 * one slot this version has a use for. Which one counts is the roster's (GroupRosterRules R7), asked through `counted`.
 *
 * - **Set:** the file is sealed, put at one relay of ours for anyone to read, and only then signed. The relay is the
 *   first of `relays` that is ours and offers it, so one the app comes with when we use it. None offers it: refused.
 * - **Held** by our account for as long as the relay allows, renewed half way to the end while it counts, released once
 *   another counts. Out of the group, it is left to run out within kLeftHoldMs: the others may still fetch it.
 * - **Fetched** without being asked from a relay the entry names that is also one of `relays`, and from no other: a
 *   relay learns the address of whoever asks it. At most one try per group per kFetchGapMs, for the picture that counts
 *   when the time is up, kMaxTries for one blob until the next start.
 *
 * What a device shows is what it keeps: a file whose blob is the one that counts; the one before goes at once. Follow
 * and Start return at once and work on `post`; Set and Clear block (network): a worker. Close, or the destructor, ends
 * the transfers and waits for what runs. Thread-safe.
 */
class GroupAssets : public Module {
public:
  /** A relay whose store may be asked. */
  struct Relay {
    RelayId relay_id;
    /** Our account may hold there. */
    bool ours = false;
  };
  struct Ports {
    /** The relays this device may ask without being told to, the ones the app comes with first. */
    std::function<std::vector<Relay>()> relays;
    /** The store at one of `relays`; null when it cannot be reached now. */
    std::function<std::shared_ptr<content::NodeRelayStore>(const RelayId&)> store;
    /** The groups this device knows. */
    std::function<std::vector<std::string>()> groups;
    /** What counts for the group's picture (GroupMembershipWorkflow::PictureOf). */
    std::function<GroupMembershipWorkflow::PictureNow(const std::string& group_id)> counted;
    /** Whether we may set the group's picture now, before anything is put anywhere. */
    std::function<Roe<void>(const std::string& group_id)> may_set;
    /** Signs the change that says this picture (none: taken away), and sends it to the members. */
    std::function<Roe<void>(const std::string& group_id, const std::optional<content::SealedPicture>& picture,
                            const std::vector<RelayId>& relays)>
        sign;
    /** The picture this device shows for the group changed. Any thread. */
    std::function<void(const std::string& group_id)> changed;
    /** Runs a job on a worker; runs one after a delay (its thread is not to be blocked). */
    std::function<void(std::function<void()>)> post;
    std::function<void(int64_t delay_ms, std::function<void()>)> later;
    /** Unix ms (a hold's times), and a clock that only goes on (the gap between fetches). */
    std::function<int64_t()> now_ms;
    std::function<int64_t()> monotonic_ms;
  };

  static constexpr int64_t kFetchGapMs = 10LL * 60 * 1000;
  static constexpr int kMaxTries = 6;
  /** Every group is looked at again this often (a hold to renew, a release that failed). */
  static constexpr int64_t kSweepMs = 12LL * 60 * 60 * 1000;
  static constexpr int64_t kLeftHoldMs = 30LL * 24 * 60 * 60 * 1000;

  GroupAssets(IGroupAssetStore& store, Ports ports);
  ~GroupAssets();
  GroupAssets(const GroupAssets&) = delete;
  GroupAssets& operator=(const GroupAssets&) = delete;

  /** Messaging is up: every group is looked at now, and then every kSweepMs. Once. */
  void Start();
  /** What counts for the group may have changed (its statement, its members, a picture change). */
  void Follow(const std::string& group_id);
  /** Nothing runs after it returns, and nothing starts. */
  void Close();

  /**
   * Sets the group's picture to `file` (a JPEG, PNG or WebP, at most content::kMaxSealedPictureBytes sealed). Refused
   * when we may not (`may_set`), when no relay of ours offers to hold it for the members
   * (`kGroupPictureNoRelayError`), or when the ones that may cannot be reached (`kGroupPictureUnreachableError`).
   */
  Roe<void> SetPicture(const std::string& group_id, const std::vector<uint8_t>& file);
  /** Takes the group's picture away. */
  Roe<void> ClearPicture(const std::string& group_id);
  /** A picture to show. */
  struct Shown {
    /** Another id is another picture: what was decoded for this one can be kept. */
    std::string id;
    /** A JPEG, PNG or WebP from outside: bound its pixels. One this device cannot decode shows the initials. */
    std::vector<uint8_t> file;
  };
  /** The picture to show; none: the initials. No network. */
  std::optional<Shown> Picture(const std::string& group_id) const;

private:
  /** One fetch at a time per group, and not too often. */
  struct Fetching {
    int64_t last_ms = 0;
    bool tried = false;
    BlobId blob_id;
    int tries = 0;
    bool waiting = false;
  };
  /** Counts what runs, so Close can wait for it; it outlives us for the jobs still queued. */
  struct Gate {
    std::mutex mu;
    std::condition_variable idle;
    bool open = true;
    int inside = 0;
  };
  class Inside;

  void Run(const std::string& group_id);
  void LookAt(const std::string& group_id);
  void Sweep();
  /** Puts the sealed file at the first relay of ours that takes it. */
  Roe<GroupAssetHold> PutSomewhere(const std::string& group_id, const content::SealedPictureBytes& sealed);
  void Fetch(const std::string& group_id, const GroupPicture& picture);
  struct Got {
    std::optional<std::vector<uint8_t>> file;
    /** The bytes named came, and are no such picture: trying again gives the same. */
    bool not_the_picture = false;
  };
  /** The file `picture` names, from the relays `ask`. */
  Got Get(const content::SealedPicture& picture, const std::vector<RelayId>& ask);
  void FollowLater(const std::string& group_id, int64_t delay_ms);
  void KeepHolds(const std::string& group_id);
  void Renew(const GroupAssetHold& hold, const content::SealedPicture& picture);
  void Release(const GroupAssetHold& hold);
  void LetRunOut(const GroupAssetHold& hold);
  /** We are putting or signing this blob: what counts does not know it yet. */
  bool Setting(const BlobId& blob_id) const;
  bool Closing() const;

  IGroupAssetStore& store_;
  const Ports ports_;
  const std::shared_ptr<Gate> gate_ = std::make_shared<Gate>();
  /** A kept file and what counts are read, and the file changed, as one. Taken before mu_ and the roster's lock. */
  std::mutex files_mu_;
  mutable std::mutex mu_;
  std::set<BlobId> setting_;
  std::map<std::string, Fetching> fetching_;
  /** The groups being looked at, and whether each has to be again. */
  std::map<std::string, bool> looking_;
  bool started_ = false;
};

} // namespace pp::conversation
