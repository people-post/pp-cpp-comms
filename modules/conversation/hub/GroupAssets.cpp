#include "conversation/hub/GroupAssets.h"

#include "conversation/GroupEntries.h"
#include "conversation/types/GroupTypes.h"

#include "common/LogText.h"

#include <algorithm>
#include <utility>
#include "conversation/types/Names.h"

namespace pp::conversation {

using content::NodeRelayStore;
using content::SealedPicture;

namespace {

constexpr uint16_t kSlot = group_entries::kPicture;

/** The longest hold asked for of a relay that states a longest one: ten years. It is renewed half way. */
constexpr uint64_t kLongestHoldS = 10ULL * 365 * 24 * 60 * 60;

/** When a hold taken now ends: as late as the relay allows, kLongestHoldS at most (0: no end). */
int64_t LongestHold(const StoreUsage& usage, const int64_t now_ms) {
  return usage.max_hold_s == 0 ? 0 : now_ms + static_cast<int64_t>(std::min(usage.max_hold_s, kLongestHoldS)) * 1000;
}

} // namespace

/** Entered while something of ours runs; not entered once closed. */
class GroupAssets::Inside {
public:
  explicit Inside(std::shared_ptr<Gate> gate) : gate_(std::move(gate)) {
    std::lock_guard lock(gate_->mu);
    entered_ = gate_->open;
    gate_->inside += entered_ ? 1 : 0;
  }
  ~Inside() {
    if (entered_) {
      std::lock_guard lock(gate_->mu);
      if (--gate_->inside == 0) {
        gate_->idle.notify_all();
      }
    }
  }
  Inside(const Inside&) = delete;
  Inside& operator=(const Inside&) = delete;
  explicit operator bool() const { return entered_; }

private:
  std::shared_ptr<Gate> gate_;
  bool entered_ = false;
};

GroupAssets::GroupAssets(IGroupAssetStore& store, Ports ports) : store_(store), ports_(std::move(ports)) {
  redirectLogger("GroupAssets");
}

GroupAssets::~GroupAssets() {
  Close();
}

void GroupAssets::Close() {
  std::unique_lock lock(gate_->mu);
  gate_->open = false;
  gate_->idle.wait(lock, [this]() { return gate_->inside == 0; });
}

bool GroupAssets::Closing() const {
  std::lock_guard lock(gate_->mu);
  return !gate_->open;
}

bool GroupAssets::Setting(const BlobId& blob_id) const {
  std::lock_guard lock(mu_);
  return setting_.count(blob_id) > 0;
}

// ---- Looking at a group ----

void GroupAssets::Start() {
  {
    std::lock_guard lock(mu_);
    if (std::exchange(started_, true)) {
      return;
    }
  }
  Sweep();
}

void GroupAssets::Sweep() {
  ports_.post([this, gate = gate_]() {
    const Inside inside(gate);
    if (!inside) {
      return;
    }
    std::set<std::string> groups;
    for (const std::string& group_id : ports_.groups()) {
      groups.insert(group_id);
    }
    if (auto holds = store_.ListHolds()) {
      for (const GroupAssetHold& hold : *holds) {
        groups.insert(hold.group_id); // a group we are out of, or do not know any more
      }
    }
    for (const std::string& group_id : groups) {
      Run(group_id);
    }
    ports_.later(kSweepMs, [this, gate]() {
      if (const Inside again(gate); again) {
        Sweep();
      }
    });
  });
}

void GroupAssets::Follow(const std::string& group_id) {
  if (group_id.empty()) {
    return;
  }
  ports_.post([this, gate = gate_, group_id]() {
    if (const Inside inside(gate); inside) {
      Run(group_id);
    }
  });
}

void GroupAssets::FollowLater(const std::string& group_id, const int64_t delay_ms) {
  ports_.later(delay_ms, [this, gate = gate_, group_id]() {
    const Inside inside(gate);
    if (!inside) {
      return;
    }
    {
      std::lock_guard lock(mu_);
      fetching_[group_id].waiting = false;
    }
    Follow(group_id);
  });
}

void GroupAssets::Run(const std::string& group_id) {
  {
    std::lock_guard lock(mu_);
    if (const auto [at, ours] = looking_.try_emplace(group_id, false); !ours) {
      at->second = true; // the one looking looks once more
      return;
    }
  }
  for (;;) {
    if (!Closing()) {
      LookAt(group_id);
    }
    std::lock_guard lock(mu_);
    const auto at = looking_.find(group_id);
    if (!at->second || Closing()) {
      looking_.erase(at);
      return;
    }
    at->second = false;
  }
}

void GroupAssets::LookAt(const std::string& group_id) {
  std::optional<GroupPicture> fetch;
  {
    // The file kept is judged by what counts after it was read, and nothing is kept meanwhile: a picture is signed
    // before its file is kept, so a file seen here is never older than what counts.
    std::unique_lock files(files_mu_);
    auto kept = store_.Load(group_id, kSlot);
    if (!kept) {
      log().warning << "group asset not read group=" << group_id << ": " << kept.error().message;
      return;
    }
    const GroupMembershipWorkflow::PictureNow counted = ports_.counted(group_id);
    if (!counted.known) {
      return; // no roster to judge by yet: nothing is let go for that
    }
    if (counted.in_group) {
      const std::optional<SealedPicture> named = counted.picture ? counted.picture->picture : std::nullopt;
      const bool shown = *kept && named && (*kept)->blob_id == named->blob_id;
      if (named && !shown && !Setting(named->blob_id)) { // read before a set can keep its file and end
        fetch = counted.picture;
      }
      if (*kept && !shown) {
        if (auto removed = store_.Remove(group_id, kSlot); !removed) {
          log().warning << "group asset not removed group=" << group_id << ": " << removed.error().message;
          return;
        }
        files.unlock();
        ports_.changed(group_id);
      }
    }
  }
  if (fetch) {
    Fetch(group_id, *fetch);
  }
  KeepHolds(group_id);
}

// ---- Fetching ----

void GroupAssets::Fetch(const std::string& group_id, const GroupPicture& picture) {
  std::vector<RelayId> usable;
  for (const Relay& relay : ports_.relays()) {
    usable.push_back(relay.relay_id);
  }
  const std::vector<RelayId> ask = content::RelaysToAsk(picture.relays, usable);
  if (ask.empty()) {
    return; // held only where a stranger says: the initials
  }
  const int64_t now = ports_.monotonic_ms();
  int64_t wait = 0;
  {
    std::lock_guard lock(mu_);
    Fetching& fetching = fetching_[group_id];
    if (fetching.blob_id != picture.picture->blob_id) {
      fetching.blob_id = picture.picture->blob_id;
      fetching.tries = 0;
    }
    if (fetching.tries >= kMaxTries) {
      return;
    }
    if (fetching.tried && now - fetching.last_ms < kFetchGapMs) {
      if (std::exchange(fetching.waiting, true)) {
        return;
      }
      wait = kFetchGapMs - (now - fetching.last_ms);
    } else {
      fetching.tried = true;
      fetching.last_ms = now;
      ++fetching.tries;
    }
  }
  if (wait > 0) {
    FollowLater(group_id, wait);
    return;
  }
  const Got got = Get(*picture.picture, ask);
  if (Closing()) {
    return;
  }
  if (!got.file) {
    bool again = false;
    {
      std::lock_guard lock(mu_);
      Fetching& fetching = fetching_[group_id];
      if (got.not_the_picture && fetching.blob_id == picture.picture->blob_id) {
        fetching.tries = kMaxTries;
      }
      again = fetching.tries < kMaxTries && !std::exchange(fetching.waiting, true);
    }
    if (again) {
      FollowLater(group_id, kFetchGapMs);
    }
    return;
  }
  // It may have been replaced while it came: what is kept is only what counts.
  std::unique_lock files(files_mu_);
  const GroupMembershipWorkflow::PictureNow counted = ports_.counted(group_id);
  if (!counted.in_group || !counted.picture || !counted.picture->picture ||
      counted.picture->picture->blob_id != picture.picture->blob_id) {
    Follow(group_id);
    return;
  }
  if (auto saved =
          store_.Save({.group_id = group_id, .slot = kSlot, .blob_id = picture.picture->blob_id, .bytes = *got.file});
      !saved) {
    log().warning << "group asset not kept group=" << group_id << ": " << saved.error().message;
    return;
  }
  files.unlock();
  ports_.changed(group_id);
}

GroupAssets::Got GroupAssets::Get(const SealedPicture& picture, const std::vector<RelayId>& ask) {
  for (const RelayId& relay_id : ask) {
    const std::shared_ptr<NodeRelayStore> relay = Closing() ? nullptr : ports_.store(relay_id);
    if (!relay) {
      continue;
    }
    content::MemoryChunkSink sink;
    auto got = relay->Get(picture.blob_id, sink,
                          {.expected_length = picture.blob_length, .max_length = content::kMaxSealedPictureBytes},
                          {.cancelled = [this]() { return Closing(); }}, content::StoreReader::Anyone);
    if (!got || !got->complete()) {
      log().info << "group picture not at relay=" << logging::LogId(relay_id.ToString())
                 << (got ? "" : ": " + got.error().message);
      continue;
    }
    auto file = content::OpenPicture(picture, sink.Take());
    if (!file) {
      log().warning << "group picture does not open: " << file.error().message;
      return {.not_the_picture = true}; // the bytes are the ones named: nobody has better ones, now or later
    }
    return {.file = std::move(*file)};
  }
  return {};
}

// ---- Setting ----

Roe<GroupAssetHold> GroupAssets::PutSomewhere(const std::string& group_id, const content::SealedPictureBytes& sealed) {
  const BlobTree tree = BlobIdBuilder().Update(sealed.sealed).Finish();
  bool unreachable = false;
  for (const Relay& candidate : ports_.relays()) {
    if (!candidate.ours) {
      continue;
    }
    const std::shared_ptr<NodeRelayStore> relay = Closing() ? nullptr : ports_.store(candidate.relay_id);
    auto usage = relay ? relay->Usage() : Roe<StoreResult<StoreUsage>>(Error("not reachable"));
    if (!usage) {
      unreachable = true;
      continue;
    }
    if (!usage->outcome.ok() || !usage->answer || !usage->answer->anyone_allowed ||
        !content::CanHoldFile(*usage->answer, sealed.sealed.size())) {
      continue; // it has no store, or not one every member can read, or no room
    }
    const int64_t now = ports_.now_ms();
    const GroupAssetHold hold{.group_id = group_id,
                              .slot = kSlot,
                              .blob_id = sealed.picture.blob_id,
                              .blob_length = sealed.picture.blob_length,
                              .relay_id = candidate.relay_id,
                              .held_at = now,
                              .until = LongestHold(*usage->answer, now)};
    // Kept before the bytes go: a hold cut short by a crash is found again and released.
    if (auto kept = store_.SaveHold(hold); !kept) {
      return kept.error();
    }
    content::MemoryChunkSource source(sealed.sealed);
    auto put = relay->Put(tree, source, hold.until, {.cancelled = [this]() { return Closing(); }}, StoreRead::kAnyone);
    if (put && put->outcome.ok() && put->complete) {
      return hold;
    }
    unreachable = unreachable || !put;
    Release(hold);
  }
  return Error(unreachable ? kGroupPictureUnreachableError : kGroupPictureNoRelayError);
}

Roe<void> GroupAssets::SetPicture(const std::string& group_id, const std::vector<uint8_t>& file) {
  const Inside inside(gate_);
  if (!inside) {
    return Error(kGroupPictureUnreachableError);
  }
  if (auto may = ports_.may_set(group_id); !may) {
    return may;
  }
  auto sealed = content::SealPicture(file);
  if (!sealed) {
    return sealed.error();
  }
  const BlobId blob_id = sealed->picture.blob_id;
  {
    std::lock_guard lock(mu_);
    setting_.insert(blob_id);
  }
  const auto done = [this, &group_id, &blob_id]() {
    {
      std::lock_guard lock(mu_);
      setting_.erase(blob_id);
    }
    Follow(group_id); // what counted before is let go
  };
  auto hold = PutSomewhere(group_id, *sealed);
  if (!hold) {
    done();
    return hold.error();
  }
  if (auto signed_ = ports_.sign(group_id, sealed->picture, {hold->relay_id}); !signed_) {
    done(); // it does not count: its hold goes
    return signed_;
  }
  bool kept = false;
  {
    // Another change may count by now, and its file be kept already: ours is kept only while it is the one that counts.
    std::lock_guard files(files_mu_);
    const GroupMembershipWorkflow::PictureNow counted = ports_.counted(group_id);
    if (counted.in_group && counted.picture && counted.picture->picture &&
        counted.picture->picture->blob_id == blob_id) {
      auto saved = store_.Save({.group_id = group_id, .slot = kSlot, .blob_id = blob_id, .bytes = file});
      kept = static_cast<bool>(saved);
      if (!saved) {
        log().warning << "group asset not kept group=" << group_id << ": " << saved.error().message;
      }
    }
  }
  if (kept) {
    ports_.changed(group_id);
  }
  done();
  return {};
}

Roe<void> GroupAssets::ClearPicture(const std::string& group_id) {
  const Inside inside(gate_);
  if (!inside) {
    return Error(kGroupPictureUnreachableError);
  }
  if (auto may = ports_.may_set(group_id); !may) {
    return may;
  }
  if (auto signed_ = ports_.sign(group_id, std::nullopt, {}); !signed_) {
    return signed_;
  }
  Follow(group_id);
  return {};
}

std::optional<GroupAssets::Shown> GroupAssets::Picture(const std::string& group_id) const {
  auto kept = store_.Load(group_id, kSlot);
  if (!kept || !*kept) {
    return std::nullopt;
  }
  return Shown{.id = (*kept)->blob_id.ToString(), .file = std::move((*kept)->bytes)};
}

// ---- What our account holds ----

void GroupAssets::KeepHolds(const std::string& group_id) {
  auto holds = store_.ListHolds();
  if (!holds) {
    log().warning << "group asset holds not read: " << holds.error().message;
    return;
  }
  std::erase_if(*holds, [this, &group_id](const GroupAssetHold& hold) {
    return hold.group_id != group_id || hold.slot != kSlot || Setting(hold.blob_id);
  });
  if (holds->empty()) {
    return;
  }
  // Read only now: a picture no longer being set was signed before, so what counts knows it.
  const GroupMembershipWorkflow::PictureNow counted = ports_.counted(group_id);
  if (!counted.known) {
    return;
  }
  const std::optional<SealedPicture> named = counted.picture ? counted.picture->picture : std::nullopt;
  for (const GroupAssetHold& hold : *holds) {
    if (Closing()) {
      return;
    }
    if (!counted.in_group) {
      LetRunOut(hold);
    } else if (named && named->blob_id == hold.blob_id) {
      Renew(hold, *named);
    } else {
      Release(hold);
    }
  }
}

void GroupAssets::Renew(const GroupAssetHold& hold, const SealedPicture& picture) {
  const int64_t now = ports_.now_ms();
  if (hold.until == 0 || now < hold.held_at + (hold.until - hold.held_at) / 2) {
    return;
  }
  const std::shared_ptr<NodeRelayStore> relay = Closing() ? nullptr : ports_.store(hold.relay_id);
  auto usage = relay ? relay->Usage() : Roe<StoreResult<StoreUsage>>(Error("not reachable"));
  if (!usage || !usage->outcome.ok() || !usage->answer) {
    return; // the next sweep asks again
  }
  GroupAssetHold renewed = hold;
  renewed.held_at = now;
  renewed.until = LongestHold(*usage->answer, now);
  auto answer = relay->Hold(hold.blob_id, hold.blob_length, renewed.until, StoreRead::kAnyone);
  if (!answer || !answer->outcome.ok() || !answer->answer) {
    return;
  }
  if (!answer->answer->need.empty()) { // it ran out, or the relay lost it: the bytes again, from the file we show
    auto kept = store_.Load(hold.group_id, hold.slot);
    auto sealed = kept && *kept && (*kept)->blob_id == hold.blob_id ? content::SealAgain(picture, (*kept)->bytes)
                                                                    : Roe<ByteVector>(Error("not kept here"));
    if (!sealed) {
      log().warning << "group picture not put again group=" << hold.group_id << ": " << sealed.error().message;
      return;
    }
    const BlobTree tree = BlobIdBuilder().Update(*sealed).Finish();
    content::MemoryChunkSource source(*sealed);
    auto put =
        relay->Put(tree, source, renewed.until, {.cancelled = [this]() { return Closing(); }}, StoreRead::kAnyone);
    if (!put || !put->complete) {
      return;
    }
  }
  (void)store_.SaveHold(renewed);
}

void GroupAssets::Release(const GroupAssetHold& hold) {
  const std::shared_ptr<NodeRelayStore> relay = Closing() ? nullptr : ports_.store(hold.relay_id);
  auto released = relay ? relay->Release(hold.blob_id) : Roe<StoreOutcome>(Error("not reachable"));
  if (released && released->ok()) {
    (void)store_.DeleteHold(hold);
  } // else the next sweep asks again
}

void GroupAssets::LetRunOut(const GroupAssetHold& hold) {
  const int64_t end = ports_.now_ms() + kLeftHoldMs;
  if (hold.until != 0 && hold.until <= end) {
    (void)store_.DeleteHold(hold); // it ends by itself
    return;
  }
  const std::shared_ptr<NodeRelayStore> relay = Closing() ? nullptr : ports_.store(hold.relay_id);
  auto shortened = relay ? relay->Hold(hold.blob_id, hold.blob_length, end, StoreRead::kAnyone)
                         : Roe<StoreResult<StoreHoldAnswer>>(Error("not reachable"));
  if (shortened && shortened->outcome.ok()) {
    (void)store_.DeleteHold(hold);
  }
}

} // namespace pp::conversation
