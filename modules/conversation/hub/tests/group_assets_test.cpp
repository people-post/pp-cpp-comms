// The bytes of a group's picture (G024 9–11): put where every member can read it before it is signed, held while it
// counts and let go after, fetched only from relays this device uses, and not too often. Two devices on in-memory
// relays; the worker and the clocks are the test's.
#include "conversation/hub/GroupAssets.h"

#include "content/testing/InMemoryStoreRelay.h"
#include "conversation/testing/InMemoryGroupStores.h"
#include "core/net/testing/FakeRelaySigner.h"

#include <gtest/gtest.h>

#include <deque>
#include <future>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include "conversation/types/Names.h"

namespace pp::conversation {
namespace {

using content::NodeRelayStore;
using content::testing::InMemoryStoreRelay;
constexpr char kGroup[] = "group:g1";
constexpr int64_t kStart = 1'800'000'000'000;
constexpr int64_t kDayMs = 24LL * 60 * 60 * 1000;

RelayId Relay(const uint8_t n) {
  return RelayId::FromRaw(ByteVector(kRelayIdBytes, n)).value();
}

std::vector<uint8_t> Png(const uint8_t n, const size_t size = 3000) {
  std::vector<uint8_t> file = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
  file.resize(size, n);
  return file;
}

/** The file a device shows; empty when it shows none. */
std::vector<uint8_t> FileOf(const GroupAssets& assets) {
  auto shown = assets.Picture(kGroup);
  return shown ? std::move(shown->file) : std::vector<uint8_t>{};
}

/** The clocks and what waits on them; a test's threads are one. */
struct World {
  int64_t now = kStart;
  std::deque<std::function<void()>> jobs;
  std::multimap<int64_t, std::function<void()>> timers;
  std::map<RelayId, std::shared_ptr<InMemoryStoreRelay>> relays;

  std::shared_ptr<InMemoryStoreRelay> AddRelay(const uint8_t n) {
    auto relay = InMemoryStoreRelay::Make();
    relay->limits.anyone_allowed = true;
    relays[Relay(n)] = relay;
    return relay;
  }
  void Drain() {
    while (!jobs.empty()) {
      auto job = std::move(jobs.front());
      jobs.pop_front();
      job();
    }
  }
  void Pass(const int64_t ms) {
    const int64_t end = now + ms;
    Drain();
    while (!timers.empty() && timers.begin()->first <= end) {
      now = timers.begin()->first;
      auto job = std::move(timers.begin()->second);
      timers.erase(timers.begin());
      job();
      Drain();
    }
    now = end;
  }
};

/** What the group's entries say, shared by its members: what the roster would settle. */
struct Group {
  std::optional<GroupPicture> picture;
};

struct Device {
  Device(World& world, Group& group, std::string account, std::vector<GroupAssets::Relay> relays)
      : world(world), group(group), account(std::move(account)), relays(std::move(relays)) {
    assets = std::make_unique<GroupAssets>(
        store,
        GroupAssets::Ports{
            .relays = [this]() { return this->relays; },
            .store = [this](const RelayId& id) { return StoreAt(id); },
            .groups = [this]() { return in ? std::vector<std::string>{kGroup} : std::vector<std::string>{}; },
            .counted =
                [this](const std::string&) {
                  return GroupMembershipWorkflow::PictureNow{
                      .in_group = in, .known = known, .picture = in ? this->group.picture : std::nullopt};
                },
            .may_set = [this](const std::string&) { return may; },
            .sign = [this](const std::string&, const std::optional<content::SealedPicture>& picture,
                           const std::vector<RelayId>& at) -> Roe<void> {
              if (on_sign) {
                on_sign();
              }
              if (!signs) {
                return signs;
              }
              const uint64_t version = this->group.picture ? this->group.picture->version + 1 : 1;
              this->group.picture = GroupPicture{.version = version, .picture = picture, .relays = at};
              assets->Follow(kGroup); // as the roster's apply does
              if (on_signed) {
                on_signed();
              }
              return {};
            },
            .changed =
                [this](const std::string&) {
                  ++changes;
                  if (const auto hook = on_changed) {
                    hook();
                  }
                },
            .post = [&world](std::function<void()> job) { world.jobs.push_back(std::move(job)); },
            .later = [&world](const int64_t ms,
                              std::function<void()> job) { world.timers.emplace(world.now + ms, std::move(job)); },
            .now_ms = [&world]() { return world.now; },
            .monotonic_ms = [&world]() { return world.now - kStart; }});
    for (const auto& relay : this->relays) {
      if (relay.ours && world.relays.count(relay.relay_id) > 0) {
        world.relays[relay.relay_id]->Register(this->account);
      }
    }
  }

  std::shared_ptr<NodeRelayStore> StoreAt(const RelayId& id) {
    asked.push_back(id);
    const auto found = world.relays.find(id);
    if (found == world.relays.end()) {
      return nullptr;
    }
    return std::make_shared<NodeRelayStore>(
        NodeRelayStore::Parts{.relay_id = id,
                              .transport = found->second->Transport(),
                              .audience = std::make_shared<FixedRelayAudience>("12D3KooWRelay"),
                              .opener = found->second->Opener(),
                              .account_id = account,
                              .sign = test::FakeRelaySigner(),
                              .now_ms = [this]() { return world.now; }});
  }

  std::vector<GroupAssetHold> Holds() const { return store.ListHolds().value(); }

  World& world;
  Group& group;
  std::string account;
  std::vector<GroupAssets::Relay> relays;
  bool in = true;
  bool known = true;
  Roe<void> may;
  Roe<void> signs;
  std::function<void()> on_sign;
  std::function<void()> on_signed;
  std::function<void()> on_changed;
  int changes = 0;
  std::vector<RelayId> asked;
  InMemoryGroupAssetStore store;
  std::unique_ptr<GroupAssets> assets;
};

class GroupAssetsTest : public ::testing::Test {
protected:
  GroupAssetsTest() : app_relay(world.AddRelay(1)), own_relay(world.AddRelay(2)) {}

  World world;
  Group group;
  std::shared_ptr<InMemoryStoreRelay> app_relay;
  std::shared_ptr<InMemoryStoreRelay> own_relay;
};

TEST_F(GroupAssetsTest, APictureIsPutBeforeItIsSignedAndAMemberWithNoAccountThereReadsIt) {
  Device us(world, group, "account:us", {{Relay(1), true}, {Relay(2), true}});
  Device other(world, group, "account:other", {{Relay(1), false}}); // the app's relay, not one of theirs
  bool whole_when_signed = false;
  us.on_sign = [&]() { whole_when_signed = app_relay->HasWhole(us.Holds().at(0).blob_id); };
  ASSERT_TRUE(us.assets->SetPicture(kGroup, Png(1)));
  EXPECT_TRUE(whole_when_signed);
  EXPECT_EQ(FileOf(*us.assets), Png(1));
  ASSERT_TRUE(group.picture);
  EXPECT_EQ(group.picture->relays, std::vector<RelayId>{Relay(1)}) << "the one the app comes with, first";
  EXPECT_EQ(us.Holds().at(0).until, 0) << "as long as the relay allows: no end";
  world.Drain();
  EXPECT_EQ(app_relay->GetsOpened(), 0) << "our own is not fetched back";

  EXPECT_FALSE(other.assets->Picture(kGroup));
  other.assets->Follow(kGroup);
  world.Drain();
  EXPECT_EQ(FileOf(*other.assets), Png(1));
  EXPECT_EQ(other.changes, 1);
  other.assets->Follow(kGroup);
  world.Drain();
  EXPECT_EQ(app_relay->GetsOpened(), 1) << "once per blob";
}

// Another worker may look at the group while the picture is put and signed: before the change counts, and between that
// and the file being kept here.
TEST_F(GroupAssetsTest, LookingAtTheGroupWhileAPictureIsSetNeitherLetsItGoNorFetchesIt) {
  Device us(world, group, "account:us", {{Relay(1), true}});
  us.on_sign = [&]() {
    us.assets->Follow(kGroup);
    world.Drain();
  };
  us.on_signed = [&]() { world.Drain(); };
  ASSERT_TRUE(us.assets->SetPicture(kGroup, Png(1)));
  world.Drain();
  ASSERT_EQ(us.Holds().size(), 1u);
  EXPECT_TRUE(app_relay->Holds("account:us", us.Holds()[0].blob_id));
  EXPECT_EQ(app_relay->GetsOpened(), 0);
  EXPECT_EQ(FileOf(*us.assets), Png(1));
}

TEST_F(GroupAssetsTest, ARelayThatDoesNotOfferItToEveryoneIsPassedOverAndWithNoneItIsRefused) {
  app_relay->limits.anyone_allowed = false;
  Device us(world, group, "account:us", {{Relay(1), true}, {Relay(2), true}});
  ASSERT_TRUE(us.assets->SetPicture(kGroup, Png(1)));
  EXPECT_EQ(group.picture->relays, std::vector<RelayId>{Relay(2)});

  own_relay->limits.anyone_allowed = false;
  auto refused = us.assets->SetPicture(kGroup, Png(2));
  ASSERT_FALSE(refused);
  EXPECT_EQ(refused.error().message, kGroupPictureNoRelayError);
  app_relay->SetOffline(true);
  refused = us.assets->SetPicture(kGroup, Png(2));
  ASSERT_FALSE(refused);
  EXPECT_EQ(refused.error().message, kGroupPictureUnreachableError) << "it may offer it: try again later";
  EXPECT_EQ(group.picture->version, 1u);
  Device reader(world, group, "account:reader", {{Relay(1), false}});
  EXPECT_EQ(reader.assets->SetPicture(kGroup, Png(3)).error().message, kGroupPictureNoRelayError)
      << "a relay that is not ours is never asked to hold";
}

TEST_F(GroupAssetsTest, NothingIsPutWhenWeMayNotAndNothingStaysHeldWhenItIsNotSigned) {
  Device us(world, group, "account:us", {{Relay(1), true}});
  us.may = Error(kGroupRenameNotAllowedError);
  EXPECT_FALSE(us.assets->SetPicture(kGroup, Png(1)));
  EXPECT_FALSE(us.assets->ClearPicture(kGroup));
  EXPECT_EQ(app_relay->ChunksWritten(), 0u);
  us.may = {};
  EXPECT_FALSE(us.assets->SetPicture(kGroup, {'G', 'I', 'F'}));
  us.signs = Error(kGroupPictureNotSetError);
  EXPECT_EQ(us.assets->SetPicture(kGroup, Png(1)).error().message, kGroupPictureNotSetError);
  ASSERT_EQ(us.Holds().size(), 1u);
  const BlobId blob = us.Holds()[0].blob_id;
  world.Drain();
  EXPECT_TRUE(us.Holds().empty());
  EXPECT_FALSE(app_relay->Holds("account:us", blob));
  EXPECT_FALSE(us.assets->Picture(kGroup));
}

TEST_F(GroupAssetsTest, AnotherPictureEndsTheHoldAndTheOldOneGoesEverywhere) {
  Device us(world, group, "account:us", {{Relay(1), true}});
  Device other(world, group, "account:other", {{Relay(1), true}});
  ASSERT_TRUE(us.assets->SetPicture(kGroup, Png(1)));
  const BlobId first = us.Holds().at(0).blob_id;
  other.assets->Follow(kGroup);
  world.Drain();
  ASSERT_TRUE(other.assets->SetPicture(kGroup, Png(2)));
  us.assets->Follow(kGroup);
  world.Pass(GroupAssets::kFetchGapMs);
  EXPECT_FALSE(app_relay->Holds("account:us", first));
  EXPECT_TRUE(us.Holds().empty());
  EXPECT_EQ(FileOf(*us.assets), Png(2));

  ASSERT_TRUE(us.assets->ClearPicture(kGroup));
  other.assets->Follow(kGroup);
  world.Drain();
  EXPECT_FALSE(us.assets->Picture(kGroup));
  EXPECT_FALSE(other.assets->Picture(kGroup));
  EXPECT_TRUE(other.Holds().empty());
}

TEST_F(GroupAssetsTest, AReleaseTheRelayDidNotHearIsMadeAgain) {
  Device us(world, group, "account:us", {{Relay(1), true}});
  us.assets->Start();
  ASSERT_TRUE(us.assets->SetPicture(kGroup, Png(1)));
  const BlobId blob = us.Holds().at(0).blob_id;
  world.Drain();
  app_relay->SetOffline(true);
  ASSERT_TRUE(us.assets->ClearPicture(kGroup));
  world.Drain();
  EXPECT_EQ(us.Holds().size(), 1u);
  app_relay->SetOffline(false);
  world.Pass(GroupAssets::kSweepMs);
  EXPECT_TRUE(us.Holds().empty());
  EXPECT_FALSE(app_relay->Holds("account:us", blob));
}

TEST_F(GroupAssetsTest, ARelayOnlyTheEntryNamesIsNeverAsked) {
  const auto strangers = world.AddRelay(9);
  Device them(world, group, "account:them", {{Relay(9), true}});
  Device us(world, group, "account:us", {{Relay(1), true}});
  ASSERT_TRUE(them.assets->SetPicture(kGroup, Png(1)));
  us.assets->Follow(kGroup);
  world.Pass(kDayMs);
  EXPECT_FALSE(us.assets->Picture(kGroup));
  EXPECT_TRUE(us.asked.empty());
  EXPECT_EQ(strangers->GetsOpened(), 0);
  us.relays.push_back({Relay(9), false}); // it is one of ours now
  us.assets->Follow(kGroup);
  world.Drain();
  EXPECT_EQ(FileOf(*us.assets), Png(1));
}

TEST_F(GroupAssetsTest, OneFetchInTenMinutesTheOneThatCountsWhenTheTimeIsUp) {
  Device them(world, group, "account:them", {{Relay(1), true}});
  Device us(world, group, "account:us", {{Relay(1), true}});
  for (uint8_t n = 1; n <= 5; ++n) {
    ASSERT_TRUE(them.assets->SetPicture(kGroup, Png(n)));
    us.assets->Follow(kGroup);
    world.Drain();
  }
  EXPECT_EQ(app_relay->GetsOpened(), 1);
  EXPECT_FALSE(us.assets->Picture(kGroup)) << "the first is not the group's any more";
  world.Pass(GroupAssets::kFetchGapMs - 1);
  EXPECT_EQ(app_relay->GetsOpened(), 1);
  world.Pass(1);
  EXPECT_EQ(app_relay->GetsOpened(), 2);
  EXPECT_EQ(FileOf(*us.assets), Png(5));
}

TEST_F(GroupAssetsTest, AFetchThatFailsIsTriedAgainABoundedNumberOfTimes) {
  Device them(world, group, "account:them", {{Relay(1), true}});
  Device us(world, group, "account:us", {{Relay(1), true}});
  ASSERT_TRUE(them.assets->SetPicture(kGroup, Png(1)));
  world.Drain();
  app_relay->SetOffline(true);
  us.assets->Follow(kGroup);
  world.Pass(kDayMs);
  EXPECT_EQ(us.asked.size(), static_cast<size_t>(GroupAssets::kMaxTries));
  EXPECT_TRUE(world.timers.empty()) << "nothing waits for ever";

  us.asked.clear();
  app_relay->SetOffline(false);
  ASSERT_TRUE(them.assets->SetPicture(kGroup, Png(2)));
  us.assets->Follow(kGroup);
  world.Drain();
  EXPECT_EQ(FileOf(*us.assets), Png(2)) << "another picture starts over";
}

TEST_F(GroupAssetsTest, AHoldWithAnEndIsRenewedHalfWayAndPutAgainWhenTheRelayLostIt) {
  app_relay->limits.max_hold_s = 30 * 24 * 60 * 60;
  Device us(world, group, "account:us", {{Relay(1), true}});
  us.assets->Start();
  ASSERT_TRUE(us.assets->SetPicture(kGroup, Png(1)));
  const GroupAssetHold first = us.Holds().at(0);
  EXPECT_EQ(first.until, kStart + 30 * kDayMs);
  world.Pass(14 * kDayMs);
  EXPECT_EQ(us.Holds().at(0), first);
  world.Pass(2 * kDayMs);
  const GroupAssetHold renewed = us.Holds().at(0);
  EXPECT_GE(renewed.until, kStart + 45 * kDayMs);
  EXPECT_EQ(app_relay->ChunksWritten(), 1u) << "the relay has the bytes";

  // A relay that starts from nothing takes the same blob again, sealed from the file this device shows.
  world.relays[Relay(1)] = InMemoryStoreRelay::Make();
  world.relays[Relay(1)]->limits = app_relay->limits;
  world.relays[Relay(1)]->Register("account:us");
  world.Pass(16 * kDayMs);
  EXPECT_TRUE(world.relays[Relay(1)]->HasWhole(first.blob_id));
}

// A relay's longest hold at the most a number holds: the hold ends later than now, and is not renewed at once.
TEST_F(GroupAssetsTest, ALongestHoldAtTheMostIsAHoldWithAnEndFarOff) {
  app_relay->limits.max_hold_s = std::numeric_limits<int64_t>::max(); // the most its JSON holds
  Device us(world, group, "account:us", {{Relay(1), true}});
  us.assets->Start();
  ASSERT_TRUE(us.assets->SetPicture(kGroup, Png(1)));
  const GroupAssetHold first = us.Holds().at(0);
  EXPECT_GT(first.until, kStart + 365 * kDayMs);
  world.Pass(30 * kDayMs);
  EXPECT_EQ(us.Holds().at(0), first);
}

TEST_F(GroupAssetsTest, OutOfTheGroupThePictureStaysAWhileForTheOthersAndOnThisDevice) {
  Device us(world, group, "account:us", {{Relay(1), true}});
  Device other(world, group, "account:other", {{Relay(1), true}});
  us.assets->Start();
  ASSERT_TRUE(us.assets->SetPicture(kGroup, Png(1)));
  const BlobId blob = us.Holds().at(0).blob_id;
  world.Drain();
  us.in = false;
  us.assets->Follow(kGroup);
  world.Drain();
  EXPECT_TRUE(us.Holds().empty()) << "nothing more to do for it";
  EXPECT_TRUE(app_relay->Holds("account:us", blob)) << "it runs out by itself";
  EXPECT_EQ(FileOf(*us.assets), Png(1)) << "the chat we kept";
  other.assets->Follow(kGroup);
  world.Drain();
  EXPECT_EQ(FileOf(*other.assets), Png(1));
}

// Another change counts between our signature and our file being kept: what is kept is the picture that counts.
TEST_F(GroupAssetsTest, APictureReplacedWhileItIsSetIsNotShownInPlaceOfTheOneThatCounts) {
  Device other(world, group, "account:other", {{Relay(1), true}});
  ASSERT_TRUE(other.assets->SetPicture(kGroup, Png(7)));
  const GroupPicture theirs{.version = 9, .picture = group.picture->picture, .relays = group.picture->relays};
  group.picture.reset();
  world.jobs.clear();

  Device us(world, group, "account:us", {{Relay(1), true}});
  us.on_signed = [&]() {
    group.picture = theirs;
    world.Drain();
  };
  ASSERT_TRUE(us.assets->SetPicture(kGroup, Png(1)));
  EXPECT_EQ(FileOf(*us.assets), Png(7)) << "ours never counted by the time it could be kept";
  EXPECT_EQ(us.changes, 1);
  world.Drain();
  EXPECT_EQ(FileOf(*us.assets), Png(7));
  EXPECT_TRUE(us.Holds().empty());
}

// A look that began before our file was kept ends after it: it does not fetch what was just kept here.
TEST_F(GroupAssetsTest, ALookThatSpansTheEndOfASetFetchesNothing) {
  Device us(world, group, "account:us", {{Relay(1), true}});
  ASSERT_TRUE(us.assets->SetPicture(kGroup, Png(1)));
  world.Drain();
  std::promise<void> is_signed;
  std::promise<void> go_on;
  us.on_signed = [&]() {
    is_signed.set_value();
    go_on.get_future().wait();
  };
  std::thread setting([&]() { EXPECT_TRUE(us.assets->SetPicture(kGroup, Png(2))); });
  is_signed.get_future().wait();
  us.on_changed = [&]() { // the look took the first picture away, and has let go of the files
    us.on_changed = nullptr;
    go_on.set_value();
    setting.join();
  };
  world.Drain();
  EXPECT_EQ(app_relay->GetsOpened(), 0);
  EXPECT_EQ(FileOf(*us.assets), Png(2));
}

TEST_F(GroupAssetsTest, AFileThatIsNotThePictureNamedIsNotFetchedAgain) {
  Device them(world, group, "account:them", {{Relay(1), true}});
  Device us(world, group, "account:us", {{Relay(1), true}});
  ASSERT_TRUE(them.assets->SetPicture(kGroup, Png(1)));
  group.picture->picture->key[0] ^= 1; // the bytes are the ones named; the key does not open them
  world.jobs.clear();
  us.assets->Follow(kGroup);
  world.Pass(kDayMs);
  EXPECT_EQ(app_relay->GetsOpened(), 1);
  EXPECT_FALSE(us.assets->Picture(kGroup));
}

TEST_F(GroupAssetsTest, WithNoRosterToJudgeByNothingIsLetGo) {
  Device us(world, group, "account:us", {{Relay(1), true}});
  ASSERT_TRUE(us.assets->SetPicture(kGroup, Png(1)));
  world.Drain();
  us.known = false; // a restored group before its members answered
  group.picture.reset();
  us.assets->Follow(kGroup);
  world.Drain();
  EXPECT_EQ(FileOf(*us.assets), Png(1));
  EXPECT_EQ(us.Holds().size(), 1u);
}

TEST_F(GroupAssetsTest, ClosedNothingRunsAndNothingStarts) {
  Device us(world, group, "account:us", {{Relay(1), true}});
  us.assets->Start();
  us.assets->Follow(kGroup);
  us.assets->Close();
  EXPECT_FALSE(us.assets->SetPicture(kGroup, Png(1)));
  us.assets.reset(); // what is queued finds it gone
  world.Pass(kDayMs);
  EXPECT_TRUE(us.asked.empty());
}

// Real threads: pictures set, groups looked at, pictures read and the whole closed, all at once. What is left agrees.
TEST(GroupAssetsThreadsTest, SettingFollowingReadingAndClosingAtOnce) {
  const auto relay = InMemoryStoreRelay::Make();
  relay->limits.anyone_allowed = true;
  relay->Register("account:us");
  InMemoryGroupAssetStore store;
  std::mutex mu;
  std::optional<GroupPicture> counts;
  std::vector<std::thread> workers;
  const auto start = [&](std::function<void()> job) {
    std::lock_guard lock(mu);
    workers.emplace_back(std::move(job));
  };
  GroupAssets assets(
      store, GroupAssets::Ports{
                 .relays = []() { return std::vector<GroupAssets::Relay>{{Relay(1), true}}; },
                 .store =
                     [&](const RelayId& id) {
                       return std::make_shared<NodeRelayStore>(
                           NodeRelayStore::Parts{.relay_id = id,
                                                 .transport = relay->Transport(),
                                                 .audience = std::make_shared<FixedRelayAudience>("12D3KooWRelay"),
                                                 .opener = relay->Opener(),
                                                 .account_id = "account:us",
                                                 .sign = test::FakeRelaySigner(),
                                                 .now_ms = []() { return kStart; }});
                     },
                 .groups = []() { return std::vector<std::string>{kGroup}; },
                 .counted =
                     [&](const std::string&) {
                       std::lock_guard lock(mu);
                       return GroupMembershipWorkflow::PictureNow{.in_group = true, .known = true, .picture = counts};
                     },
                 .may_set = [](const std::string&) { return Roe<void>(); },
                 .sign = [&](const std::string&, const std::optional<content::SealedPicture>& picture,
                             const std::vector<RelayId>& at) -> Roe<void> {
                   std::lock_guard lock(mu);
                   counts = GroupPicture{.version = counts ? counts->version + 1 : 1, .picture = picture, .relays = at};
                   return {};
                 },
                 .changed = [](const std::string&) {},
                 .post = start,
                 .later = [](int64_t, std::function<void()>) {},
                 .now_ms = []() { return kStart; },
                 .monotonic_ms = []() { return int64_t{0}; }});
  assets.Start();
  for (uint8_t n = 1; n <= 8; ++n) {
    start([&assets, n]() { (void)assets.SetPicture(kGroup, Png(n)); });
    start([&assets]() { assets.Follow(kGroup); });
    start([&assets]() { (void)assets.Picture(kGroup); });
  }
  const auto join_all = [&]() {
    for (;;) {
      std::vector<std::thread> batch;
      {
        std::lock_guard lock(mu);
        batch.swap(workers);
      }
      if (batch.empty()) {
        return;
      }
      for (std::thread& worker : batch) {
        worker.join();
      }
    }
  };
  join_all();
  assets.Follow(kGroup);
  join_all();
  ASSERT_TRUE(counts && counts->picture);
  const auto holds = store.ListHolds().value();
  ASSERT_EQ(holds.size(), 1u) << "every picture that lost was let go";
  EXPECT_EQ(holds[0].blob_id, counts->picture->blob_id);

  start([&assets]() { (void)assets.SetPicture(kGroup, Png(9)); });
  start([&assets]() { assets.Close(); });
  join_all();
  const int opened = relay->GetsOpened();
  assets.Follow(kGroup);
  join_all();
  EXPECT_EQ(relay->GetsOpened(), opened) << "closed: nothing runs";
}

} // namespace
} // namespace pp::conversation
