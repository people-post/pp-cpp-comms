// The sender's rule (projects/file-delivery DESIGN.md § The sender's rule): version 2 only when every reader and our
// own account read it; the holder is the first of our node relays every reader lists that can hold the blob; the node
// alone only when every reader can ask, takes `first` delivery and the holder is directly reachable (checked within the
// hour), or we have no HTTPS store.
#include "messaging/attachments/FileSendRule.h"

#include <gtest/gtest.h>

#include <limits>

#include <cstdint>
#include <map>
#include <vector>
#include "messaging/types/Names.h"

namespace pp::messaging {
namespace {

constexpr int64_t kNow = 1'800'000'000'000;

RelayId Relay(const uint8_t fill) {
  return *RelayId::FromRaw(std::vector<uint8_t>(kRelayIdBytes, fill));
}

StoreUsage Room(const std::string& reach = "direct", const int64_t checked = kNow - 60'000) {
  StoreUsage usage;
  usage.standing = "active";
  usage.serving = true;
  usage.quota_bytes = 1000;
  usage.max_blob_bytes = 500;
  usage.reach = reach;
  usage.reach_checked_at = checked;
  return usage;
}

FileReader Reader(std::vector<RelayId> relays, const bool asks = true) {
  return FileReader{.reads_v2 = true, .asks = asks, .delivery = DeliveryMode::First, .node_relays = std::move(relays)};
}

struct Facts {
  std::map<RelayId, StoreUsage> usages;
  std::vector<RelayId> asked;
  FileSendFacts facts{.own_reads_v2 = true, .blob_length = 100, .now_ms = kNow};

  FileSendPlan Plan() {
    facts.usage = [this](const RelayId& relay) -> std::optional<StoreUsage> {
      asked.push_back(relay);
      const auto it = usages.find(relay);
      return it == usages.end() ? std::nullopt : std::optional<StoreUsage>(it->second);
    };
    return PlanFileSend(facts);
  }
};

TEST(FileSendRuleTest, VersionTwoOnlyWhenEveryReaderAndOurOwnDevicesReadIt) {
  Facts f;
  f.facts.readers = {Reader({}), Reader({})};
  EXPECT_TRUE(f.Plan().version2);
  f.facts.readers[1].reads_v2 = false;
  EXPECT_EQ(f.Plan(), FileSendPlan{}) << "one reader on an older app: version 1, as today";
  f.facts.readers[1].reads_v2 = true;
  f.facts.own_reads_v2 = false;
  EXPECT_EQ(f.Plan(), FileSendPlan{}) << "our own other device on an older app";
}

TEST(FileSendRuleTest, TheHolderIsTheFirstOfOursEveryReaderListsWithRoom) {
  Facts f;
  f.facts.our_node_relays = {Relay(1), Relay(2), Relay(3)};
  f.facts.readers = {Reader({Relay(2), Relay(3)}), Reader({Relay(3), Relay(2)})};
  f.usages[Relay(2)] = Room();
  f.usages[Relay(2)].bytes_held = 950; // no room for 100 more
  f.usages[Relay(3)] = Room();
  const FileSendPlan plan = f.Plan();
  ASSERT_TRUE(plan.holder);
  EXPECT_EQ(*plan.holder, Relay(3));
  EXPECT_EQ(plan.hold_until, kNow + 30LL * 24 * 60 * 60 * 1000);
  EXPECT_EQ(f.asked, (std::vector<RelayId>{Relay(2), Relay(3)})) << "a relay not every reader lists is not asked";

  Facts none;
  none.facts.our_node_relays = {Relay(1)};
  none.facts.readers = {Reader({Relay(1)})};
  const FileSendPlan https_only = none.Plan(); // it did not answer
  EXPECT_TRUE(https_only.version2);
  EXPECT_FALSE(https_only.holder);
  EXPECT_TRUE(https_only.https);
}

TEST(FileSendRuleTest, TheNodeAloneNeedsAskingReadersFirstDeliveryAndADirectReachThisHour) {
  Facts f;
  f.facts.our_node_relays = {Relay(1)};
  f.facts.readers = {Reader({Relay(1)}), Reader({Relay(1)})};
  f.usages[Relay(1)] = Room();
  EXPECT_FALSE(f.Plan().https) << "node alone";

  f.facts.readers[1].asks = false;
  EXPECT_TRUE(f.Plan().https) << "a reader that cannot ask for a lost copy";
  f.facts.readers[1].asks = true;
  f.facts.readers[1].delivery = DeliveryMode::All;
  EXPECT_TRUE(f.Plan().https) << "a reader delivered to every relay";
  f.facts.readers[1].delivery = DeliveryMode::First;
  f.usages[Relay(1)] = Room("punch_only");
  EXPECT_TRUE(f.Plan().https);
  f.usages[Relay(1)] = Room("unknown");
  EXPECT_TRUE(f.Plan().https) << "unknown reads as punch_only";
  f.usages[Relay(1)] = Room("direct", kNow - 2 * 60 * 60 * 1000);
  EXPECT_TRUE(f.Plan().https) << "checked two hours ago";
  constexpr int64_t kSkew = 5 * 60 * 1000;
  f.usages[Relay(1)] = Room("direct", kNow + kSkew);
  EXPECT_FALSE(f.Plan().https) << "a clock a little ahead of ours";
  for (const int64_t ahead : {kSkew + 1, std::numeric_limits<int64_t>::max() - kNow}) {
    f.usages[Relay(1)] = Room("direct", kNow + ahead);
    EXPECT_TRUE(f.Plan().https) << "checked " << ahead << " ms from now is no check this hour";
  }
  for (const int64_t none : {std::numeric_limits<int64_t>::min(), int64_t{-1}, int64_t{0}}) {
    f.usages[Relay(1)] = Room("direct", none);
    EXPECT_TRUE(f.Plan().https) << "no time of a check: " << none;
  }

  f.facts.has_https_store = false;
  const FileSendPlan no_https = f.Plan();
  EXPECT_TRUE(no_https.holder);
  EXPECT_FALSE(no_https.https) << "no HTTPS store: the node alone whenever there is a holder";
}

} // namespace
} // namespace pp::messaging
