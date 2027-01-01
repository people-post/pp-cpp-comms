// A node relay's store for our account (content/NodeRelayStore.h, projects/file-delivery fd2): the holder's checks,
// the hold's end, a put with its hold, a get checked chunk by chunk, one more try on a relayed link, a release.

#include "content/NodeRelayStore.h"
#include "content/testing/InMemoryStoreRelay.h"
#include "content/testing/StoreHttpsFront.h"
#include "core/net/HttpRelayTransport.h"
#include "core/net/testing/FakeRelaySigner.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <vector>
#include "content/types/Names.h"

namespace pp::content {
namespace {

constexpr int64_t kNowMs = 1'800'000'000'000;
const std::string kUs = "account:us";

std::vector<uint8_t> Pattern(const uint64_t length, const uint8_t salt = 0) {
  std::vector<uint8_t> out(length);
  for (uint64_t k = 0; k < length; ++k) {
    out[k] = static_cast<uint8_t>((k * 7 + salt) % 251);
  }
  return out;
}

struct Fixture {
  std::shared_ptr<testing::InMemoryStoreRelay> relay = testing::InMemoryStoreRelay::Make();
  NodeRelayStore store{NodeRelayStore::Parts{.relay_id = *RelayId::FromRaw(std::vector<uint8_t>(kRelayIdBytes, 7)),
                                             .transport = relay->Transport(),
                                             .audience = std::make_shared<FixedRelayAudience>("12D3KooWNodeRelay"),
                                             .opener = relay->Opener(),
                                             .account_id = kUs,
                                             .sign = test::FakeRelaySigner(),
                                             .now_ms = [] { return kNowMs; }}};

  Fixture() { relay->Register(kUs); }
};

StoreUsage Active() {
  StoreUsage usage;
  usage.standing = "active";
  usage.serving = true;
  usage.quota_bytes = 100;
  usage.bytes_held = 40;
  usage.max_blob_bytes = 50;
  return usage;
}

TEST(NodeRelayStoreTest, AHolderMustBeActiveServingNotEndingAndHaveRoom) {
  EXPECT_TRUE(CanHoldFile(Active(), 50));
  EXPECT_FALSE(CanHoldFile(Active(), 51)); // past max_blob_bytes
  EXPECT_FALSE(CanHoldFile(Active(), 0));

  StoreUsage full = Active();
  full.bytes_held = 60;
  EXPECT_TRUE(CanHoldFile(full, 40));
  EXPECT_FALSE(CanHoldFile(full, 41)); // past the quota

  StoreUsage grace = Active();
  grace.standing = "grace";
  EXPECT_FALSE(CanHoldFile(grace, 1));
  StoreUsage relayed = Active();
  relayed.serving = false;
  EXPECT_FALSE(CanHoldFile(relayed, 1));
  StoreUsage ending = Active();
  ending.ends_at = kNowMs + 1000;
  EXPECT_FALSE(CanHoldFile(ending, 1));
}

TEST(NodeRelayStoreTest, AHoldLasts30DaysOrTheRelaysLongest) {
  StoreUsage usage;
  EXPECT_EQ(FileHoldUntil(usage, kNowMs), kNowMs + kFileHoldMs); // 0: no limit
  usage.max_hold_s = 7 * 86400;
  EXPECT_EQ(FileHoldUntil(usage, kNowMs), kNowMs + 7LL * 86400 * 1000);
  usage.max_hold_s = 90 * 86400;
  EXPECT_EQ(FileHoldUntil(usage, kNowMs), kNowMs + kFileHoldMs);
  for (const uint64_t most : {std::numeric_limits<uint64_t>::max() / 1000 + 1, std::numeric_limits<uint64_t>::max()}) {
    usage.max_hold_s = most;
    EXPECT_EQ(FileHoldUntil(usage, kNowMs), kNowMs + kFileHoldMs) << most;
  }
}

TEST(NodeRelayStoreTest, APutHoldsThenSendsAndAGetChecksItBack) {
  Fixture f;
  const std::vector<uint8_t> sealed = Pattern(2 * kBlobChunkBytes + 99);
  const BlobTree tree = BlobIdBuilder().Update(sealed).Finish();
  MemoryChunkSource source(sealed);

  auto put = f.store.Put(tree, source, kNowMs + kFileHoldMs);
  ASSERT_TRUE(static_cast<bool>(put)) << put.error().message;
  EXPECT_TRUE(put->outcome.ok());
  EXPECT_TRUE(put->complete);
  EXPECT_TRUE(f.relay->Holds(kUs, tree.id()));
  EXPECT_EQ(f.relay->BytesOf(tree.id()), sealed);

  MemoryChunkSink sink;
  auto got = f.store.Get(tree.id(), sink, StoreGetOptions{.expected_length = sealed.size()});
  ASSERT_TRUE(static_cast<bool>(got)) << got.error().message;
  EXPECT_TRUE(got->outcome.ok());
  EXPECT_TRUE(got->complete());
  EXPECT_EQ(sink.Take(), sealed);

  auto usage = f.store.Usage();
  ASSERT_TRUE(static_cast<bool>(usage));
  ASSERT_TRUE(usage->answer.has_value());
  EXPECT_EQ(usage->answer->bytes_held, sealed.size());
}

TEST(NodeRelayStoreTest, ABlobTheRelayHasNeedsNoBytes) {
  Fixture f;
  const std::vector<uint8_t> sealed = Pattern(5000, 3);
  f.relay->Register("account:other");
  f.relay->Seed("account:other", sealed, 0);
  const BlobTree tree = BlobIdBuilder().Update(sealed).Finish();
  MemoryChunkSource source(sealed);

  auto put = f.store.Put(tree, source, kNowMs + 1000);
  ASSERT_TRUE(static_cast<bool>(put));
  EXPECT_TRUE(put->complete);
  EXPECT_EQ(f.relay->ChunksWritten(), 0u);
  EXPECT_TRUE(f.relay->Holds(kUs, tree.id()));
}

TEST(NodeRelayStoreTest, ARelayedLinkIsTriedOnceMore) {
  Fixture f;
  const std::vector<uint8_t> sealed = Pattern(3000, 5);
  const BlobTree tree = BlobIdBuilder().Update(sealed).Finish();
  MemoryChunkSource source(sealed);

  f.relay->RelayNextOpens(1);
  auto put = f.store.Put(tree, source, kNowMs + 1000);
  ASSERT_TRUE(static_cast<bool>(put));
  EXPECT_TRUE(put->complete);

  f.relay->RelayNextOpens(2);
  MemoryChunkSink sink;
  auto got = f.store.Get(tree.id(), sink, StoreGetOptions{.expected_length = sealed.size()});
  ASSERT_TRUE(static_cast<bool>(got));
  EXPECT_TRUE(StoreRelayed(got->outcome)); // twice relayed: another source
}

TEST(NodeRelayStoreTest, RefusalsComeBackAsOutcomes) {
  Fixture f;
  const std::vector<uint8_t> sealed = Pattern(3000, 9);
  const BlobTree tree = BlobIdBuilder().Update(sealed).Finish();
  MemoryChunkSource source(sealed);

  f.relay->RefuseNextHold(413, kQuotaExceededCode);
  auto put = f.store.Put(tree, source, kNowMs + 1000);
  ASSERT_TRUE(static_cast<bool>(put));
  EXPECT_EQ(put->outcome.code, StoreCode::kQuotaExceeded);
  EXPECT_FALSE(put->complete);

  MemoryChunkSink sink;
  auto missing = f.store.Get(tree.id(), sink, StoreGetOptions{});
  ASSERT_TRUE(static_cast<bool>(missing));
  EXPECT_EQ(missing->outcome.code, StoreCode::kBlobNotFound);
}

TEST(NodeRelayStoreTest, AReleaseEndsTheHoldAndTheLastHoldTakesTheBlob) {
  Fixture f;
  const std::vector<uint8_t> sealed = Pattern(4000, 2);
  const BlobTree tree = BlobIdBuilder().Update(sealed).Finish();
  MemoryChunkSource source(sealed);
  ASSERT_TRUE(static_cast<bool>(f.store.Put(tree, source, kNowMs + 1000)));

  auto released = f.store.Release(tree.id());
  ASSERT_TRUE(static_cast<bool>(released));
  EXPECT_TRUE(released->ok());
  EXPECT_FALSE(f.relay->Holds(kUs, tree.id()));
  EXPECT_FALSE(f.relay->HasWhole(tree.id()));
  // Releasing again succeeds.
  auto again = f.store.Release(tree.id());
  ASSERT_TRUE(static_cast<bool>(again));
  EXPECT_TRUE(again->ok());
}

/** The same relay, reached over HTTPS. */
struct HttpsFixture {
  std::shared_ptr<testing::InMemoryStoreRelay> relay = testing::InMemoryStoreRelay::Make();
  testing::StoreHttpsFront front{relay};
  NodeRelayStore store{NodeRelayStore::Parts{.relay_id = *RelayId::FromRaw(std::vector<uint8_t>(kRelayIdBytes, 7)),
                                             .transport = std::make_shared<HttpRelayTransport>(front.Origin()),
                                             .audience = std::make_shared<FixedRelayAudience>("12D3KooWNodeRelay"),
                                             .https = StoreHttpsBinding{.base_url = front.Origin()},
                                             .account_id = kUs,
                                             .sign = test::FakeRelaySigner(),
                                             .now_ms = [] { return kNowMs; }}};

  HttpsFixture() {
    relay->limits.anyone_allowed = true;
    relay->Register(kUs);
  }
};

TEST(NodeRelayStoreHttpsTest, APutAGetAndAReleaseGoAsOnAmp) {
  HttpsFixture f;
  const std::vector<uint8_t> sealed = Pattern(2 * kBlobChunkBytes + 99);
  const BlobTree tree = BlobIdBuilder().Update(sealed).Finish();
  MemoryChunkSource source(sealed);
  auto put = f.store.Put(tree, source, kNowMs + kFileHoldMs);
  ASSERT_TRUE(static_cast<bool>(put)) << put.error().message;
  EXPECT_TRUE(put->complete);
  EXPECT_EQ(f.relay->BytesOf(tree.id()), sealed);

  MemoryChunkSink sink;
  auto got = f.store.Get(tree.id(), sink, StoreGetOptions{.expected_length = sealed.size()});
  ASSERT_TRUE(static_cast<bool>(got)) << got.error().message;
  EXPECT_TRUE(got->complete());
  EXPECT_EQ(sink.Take(), sealed);

  // Again: the relay has it whole, so no bytes go.
  const uint64_t written = f.relay->ChunksWritten();
  auto again = f.store.Put(tree, source, kNowMs + kFileHoldMs);
  ASSERT_TRUE(static_cast<bool>(again)) << again.error().message;
  EXPECT_TRUE(again->complete);
  EXPECT_EQ(f.relay->ChunksWritten(), written);

  auto released = f.store.Release(tree.id());
  ASSERT_TRUE(static_cast<bool>(released)) << released.error().message;
  EXPECT_FALSE(f.relay->HasWhole(tree.id()));
}

TEST(NodeRelayStoreHttpsTest, ABlobHeldForAnyoneIsReadWithoutSayingWhoReads) {
  HttpsFixture f;
  const std::vector<uint8_t> open_blob = Pattern(5000, 1);
  const std::vector<uint8_t> closed_blob = Pattern(5000, 2);
  const BlobTree open_tree = BlobIdBuilder().Update(open_blob).Finish();
  const BlobTree closed_tree = BlobIdBuilder().Update(closed_blob).Finish();
  MemoryChunkSource open_source(open_blob);
  MemoryChunkSource closed_source(closed_blob);
  ASSERT_TRUE(f.store.Put(open_tree, open_source, 0, {}, StoreRead::kAnyone)->complete);
  ASSERT_TRUE(f.store.Put(closed_tree, closed_source, 0)->complete);

  MemoryChunkSink sink;
  auto got = f.store.Get(open_tree.id(), sink, {}, {}, StoreReader::Anyone);
  ASSERT_TRUE(static_cast<bool>(got)) << got.error().message;
  EXPECT_TRUE(got->complete());
  EXPECT_EQ(sink.Take(), open_blob);
  ASSERT_FALSE(f.front.Gets().empty());
  for (const Object& get : f.front.Gets()) {
    EXPECT_FALSE(get.getString("account_id").has_value()) << "the relay learns no account";
    EXPECT_FALSE(get.getString("signature").has_value());
  }
  MemoryChunkSink refused;
  auto closed = f.store.Get(closed_tree.id(), refused, {}, {}, StoreReader::Anyone);
  ASSERT_TRUE(static_cast<bool>(closed));
  EXPECT_EQ(closed->outcome.code, StoreCode::kBlobNotFound) << "held for accounts only";
}

TEST(NodeRelayStoreHttpsTest, WhatTheRelayDoesNotOfferComesBackAsAnOutcome) {
  HttpsFixture f;
  f.relay->limits.anyone_allowed = false;
  const std::vector<uint8_t> sealed = Pattern(3000);
  const BlobTree tree = BlobIdBuilder().Update(sealed).Finish();
  MemoryChunkSource source(sealed);
  auto put = f.store.Put(tree, source, 0, {}, StoreRead::kAnyone);
  ASSERT_TRUE(static_cast<bool>(put)) << put.error().message;
  EXPECT_EQ(put->outcome.code, StoreCode::kNotOffered);

  f.front.StopServing();
  auto none = f.store.Put(tree, source, 0);
  ASSERT_TRUE(static_cast<bool>(none)) << none.error().message;
  EXPECT_EQ(none->outcome.code, StoreCode::kStoreUnavailable);
  EXPECT_EQ(none->outcome.reason, StoreUnavailableReason::kNotServed);
}

} // namespace
} // namespace pp::content
