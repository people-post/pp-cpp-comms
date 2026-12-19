// The file ask and its offer (projects/file-delivery fd6): each notice reads back as built, a version 1 file by its
// content hash; a broken one is refused, another control type is none; both families are kept a week and hand on the
// sending account.
#include "messaging/FileAsk.h"

#include "core/crypto/RelayId.h"
#include "core/crypto/blob/BlobId.h"

#include "common/ValueJson.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>
#include "messaging/types/Names.h"

namespace pp::messaging {
namespace {

std::string RelayText(const uint8_t fill) {
  return RelayId::FromRaw(std::vector<uint8_t>(kRelayIdBytes, fill))->ToString();
}

std::string BlobText() {
  return BlobId::Of(std::vector<uint8_t>{1, 2, 3}).ToString();
}

ThreadMessage WithDetail(const std::string& control_type, const std::string& detail) {
  Object payload;
  payload.set("control_type", control_type);
  payload.set("detail", detail);
  ThreadMessage message;
  message.content_type = ChatContentType::System;
  message.payload_json = DumpJson(payload);
  return message;
}

FileAsk AnAsk() {
  return FileAsk{.message_id = "m1",
                 .group_id = "g1",
                 .file = AskedFile{.blob_id = BlobText()},
                 .to_device = "12D3KooWsender",
                 .from_device = "12D3KooWreader",
                 .can_https = true,
                 .can_nodes = {RelayText(1), RelayText(2)}};
}

TEST(FileAskTest, AnAskReadsBackAsBuiltAVersion1FileByItsHash) {
  auto built = file_ask::BuildAsk(AnAsk());
  ASSERT_TRUE(built) << built.error().message;
  auto parsed = file_ask::ParseAsk(*built);
  ASSERT_TRUE(parsed && parsed->has_value());
  const FileAsk& ask = **parsed;
  EXPECT_EQ(ask.message_id, "m1");
  EXPECT_EQ(ask.group_id, "g1");
  EXPECT_EQ(ask.file, AnAsk().file);
  EXPECT_EQ(ask.to_device, "12D3KooWsender");
  EXPECT_EQ(ask.from_device, "12D3KooWreader");
  EXPECT_TRUE(ask.can_https);
  EXPECT_EQ(ask.can_nodes, AnAsk().can_nodes);

  FileAsk v1 = AnAsk();
  v1.file = AskedFile{.content_hash = std::string(64, 'a')};
  v1.group_id.clear();
  v1.can_nodes.clear();
  auto v1_parsed = file_ask::ParseAsk(*file_ask::BuildAsk(v1));
  ASSERT_TRUE(v1_parsed && v1_parsed->has_value());
  EXPECT_EQ((*v1_parsed)->file.content_hash, std::string(64, 'a'));
  EXPECT_TRUE((*v1_parsed)->file.blob_id.empty());
  EXPECT_TRUE((*v1_parsed)->group_id.empty());
}

TEST(FileAskTest, OffersReadBackAsBuilt) {
  const std::vector<FileOffer> offers = {
      FileOffer{.message_id = "m1",
                .file = AskedFile{.blob_id = BlobText()},
                .result = FileOfferResult::Node,
                .relay_id = RelayText(3),
                .expires_at = 1'800'000'000'000},
      FileOffer{.message_id = "m1",
                .file = AskedFile{.content_hash = std::string(64, 'b')},
                .result = FileOfferResult::Url,
                .url = "https://relay.invalid/f/abc",
                .expires_at = 1'800'000'000'001},
      FileOffer{.message_id = "m1",
                .file = AskedFile{.blob_id = BlobText()},
                .result = FileOfferResult::Busy,
                .retry_after_s = 3600},
      FileOffer{.message_id = "m1", .file = AskedFile{.blob_id = BlobText()}, .result = FileOfferResult::Gone},
      FileOffer{.message_id = "m1", .file = AskedFile{.blob_id = BlobText()}, .result = FileOfferResult::CannotPlace},
  };
  for (const FileOffer& offer : offers) {
    auto built = file_ask::BuildOffer(offer);
    ASSERT_TRUE(built) << built.error().message;
    auto parsed = file_ask::ParseOffer(*built);
    ASSERT_TRUE(parsed && parsed->has_value());
    EXPECT_EQ(**parsed, offer) << static_cast<int>(offer.result);
  }
}

TEST(FileAskTest, ABrokenNoticeIsRefusedAndAnotherTypeIsNone) {
  FileAsk both = AnAsk();
  both.file.content_hash = std::string(64, 'a');
  EXPECT_FALSE(file_ask::BuildAsk(both)) << "one name for the file, not two";
  FileAsk no_device = AnAsk();
  no_device.to_device.clear();
  EXPECT_FALSE(file_ask::BuildAsk(no_device));
  EXPECT_FALSE(file_ask::BuildOffer(
      FileOffer{.message_id = "m1", .file = AskedFile{.blob_id = BlobText()}, .result = FileOfferResult::Node}))
      << "a node offer names its relay";

  EXPECT_FALSE(file_ask::ParseAsk(WithDetail(kFileAskControlType, "not json")));
  EXPECT_FALSE(file_ask::ParseAsk(WithDetail(
      kFileAskControlType, R"({"message_id":"m1","blob_id":"blob:nope","to_device":"a","from_device":"b"})")));
  EXPECT_FALSE(file_ask::ParseAsk(WithDetail(kFileAskControlType, R"({"message_id":"m1","content_hash":")" +
                                                                      std::string(64, 'a') +
                                                                      R"(","to_device":"a","from_device":"b",)"
                                                                      R"("can":{"nodes":["not a relay"]}})")));
  EXPECT_FALSE(file_ask::ParseOffer(
      WithDetail(kFileOfferControlType,
                 R"({"message_id":"m1","content_hash":")" + std::string(64, 'a') + R"(","result":"teleported"})")));

  auto other = file_ask::ParseAsk(WithDetail("copy_ask", "{}"));
  ASSERT_TRUE(other);
  EXPECT_FALSE(other->has_value());
  auto offer_as_ask = file_ask::ParseAsk(*file_ask::BuildOffer(
      FileOffer{.message_id = "m1", .file = AskedFile{.blob_id = BlobText()}, .result = FileOfferResult::Gone}));
  ASSERT_TRUE(offer_as_ask);
  EXPECT_FALSE(offer_as_ask->has_value());
}

TEST(FileAskTest, BothFamiliesAreKeptAWeekAndHandOnTheSender) {
  std::string asker;
  SystemControlFamily asks = file_ask::MakeAskFamily([&](FileAsk ask, std::string account) {
    asker = account;
    EXPECT_EQ(ask.message_id, "m1");
  });
  EXPECT_TRUE(asks.week_lane);
  EXPECT_EQ(asks.lane_max_age_ms, kWeekLaneMaxAgeMs);
  ThreadMessage ask = *file_ask::BuildAsk(AnAsk());
  EXPECT_TRUE(asks.owns(ask));
  SystemControlContext context;
  context.sender_identity = "account:reader";
  ASSERT_TRUE(asks.apply(ask, context));
  EXPECT_EQ(asker, "account:reader");

  std::string answerer;
  SystemControlFamily offers = file_ask::MakeOfferFamily([&](FileOffer, std::string account) { answerer = account; });
  EXPECT_TRUE(offers.week_lane);
  EXPECT_EQ(offers.lane_max_age_ms, kWeekLaneMaxAgeMs);
  ThreadMessage offer = *file_ask::BuildOffer(
      FileOffer{.message_id = "m1", .file = AskedFile{.blob_id = BlobText()}, .result = FileOfferResult::Gone});
  EXPECT_FALSE(offers.owns(ask));
  EXPECT_TRUE(offers.owns(offer));
  context.sender_identity = "account:sender";
  ASSERT_TRUE(offers.apply(offer, context));
  EXPECT_EQ(answerer, "account:sender");
}

} // namespace
} // namespace pp::messaging
