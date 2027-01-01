#include "messaging/SentCopy.h"

#include "content/RelayFile.h"
#include "delivery/ChatPayloadCodec.h"
#include "messaging/EditMessage.h"

#include "common/ValueJson.h"

#include <gtest/gtest.h>

#include <limits>

#include "messaging/types/Names.h"

namespace pp::messaging {
namespace {

ThreadMessage SentText(const std::string& text) {
  ThreadMessage sent;
  sent.id = "m-1";
  sent.content_type = ChatContentType::Text;
  sent.text = text;
  sent.timestamp = 1'761'235'200'000;
  return sent;
}

/** The notice as a sibling reads it: through the wire's ChatPayload (a system payload keeps only its type and detail). */
ThreadMessage OverTheWire(const ThreadMessage& notice) {
  ThreadMessage read;
  EXPECT_TRUE(ChatPayloadCodec::ApplyRowToMessage(ChatPayloadCodec::EncodeToRow(notice).value(), read));
  return read;
}

TEST(SentCopyTest, ADirectMessageCarriesItsContentAndPeer) {
  auto built = sent_copy::BuildNotice(SentText("on my phone"), SentCopyTarget{.peer_account = "account:bob"});
  ASSERT_TRUE(built) << built.error().message;
  EXPECT_NE(built->id, "m-1") << "the notice is a message of its own";
  const ThreadMessage notice_read = OverTheWire(*built);
  const ThreadMessage* notice = &notice_read;
  EXPECT_EQ(notice->content_type, ChatContentType::System);
  auto copy = sent_copy::Parse(*notice);
  ASSERT_TRUE(copy) << copy.error().message;
  ASSERT_TRUE(copy->has_value());
  EXPECT_EQ((*copy)->target.peer_account, "account:bob");
  EXPECT_TRUE((*copy)->target.group_id.empty());
  EXPECT_EQ((*copy)->message.id, "m-1");
  EXPECT_EQ((*copy)->message.text, "on my phone");
  EXPECT_EQ((*copy)->message.timestamp, 1'761'235'200'000);
  EXPECT_EQ((*copy)->message.content_type, ChatContentType::Text);
}

// The time a copy states, at the least and the most a number holds, is one the file rules can count with.
TEST(SentCopyTest, ATimeAtTheLeastOrTheMostIsCountedWith) {
  constexpr int64_t kNow = 2'000'000'000'000;
  const std::string link =
      "https://api.pp.example/api/relay/v1/blob/0b8c2a52-6f2e-4a52-9d1e-1f2a3b4c5d6e/download?t=token";
  for (const int64_t at : {std::numeric_limits<int64_t>::min(), std::numeric_limits<int64_t>::max()}) {
    ThreadMessage sent = SentText("x");
    sent.timestamp = at;
    auto notice = sent_copy::BuildNotice(sent, SentCopyTarget{.peer_account = "account:bob"});
    ASSERT_TRUE(notice);
    auto copy = sent_copy::Parse(OverTheWire(*notice));
    ASSERT_TRUE(copy && copy->has_value());
    EXPECT_EQ(content::RelayFileGone(link, (*copy)->message.timestamp, kNow, nullptr), at < 0) << at;
  }
}

TEST(SentCopyTest, AGroupMessageCarriesItsGroup) {
  auto notice = sent_copy::BuildNotice(SentText("hi all"), SentCopyTarget{.group_id = "group:hike"});
  ASSERT_TRUE(notice);
  auto copy = sent_copy::Parse(OverTheWire(*notice));
  ASSERT_TRUE(copy && copy->has_value());
  EXPECT_EQ((*copy)->target.group_id, "group:hike");
}

TEST(SentCopyTest, ControlsAreNotCopiedReactionsAndDeletesAre) {
  ThreadMessage control = SentText("x");
  control.content_type = ChatContentType::System;
  EXPECT_FALSE(sent_copy::Mirrored(control));
  control.payload_json = R"({"control_type":"call_invite"})";
  EXPECT_FALSE(sent_copy::Mirrored(control)) << "a Signal";
  control.payload_json = R"({"control_type":"send_failure"})";
  EXPECT_FALSE(sent_copy::Mirrored(control)) << "a local line";
  control.payload_json = R"({"control_type":"node_invite"})";
  EXPECT_TRUE(sent_copy::Mirrored(control)) << "a Fact on the stream: as any message of its chat";
  ThreadMessage reaction = SentText("");
  reaction.content_type = ChatContentType::Annotation;
  EXPECT_TRUE(sent_copy::Mirrored(reaction)) << "applied on the sibling as a peer's is";
  EXPECT_TRUE(sent_copy::Mirrored(SentText("hello")));
  EXPECT_FALSE(sent_copy::BuildNotice(SentText("x"), SentCopyTarget{}));
  EXPECT_FALSE(sent_copy::BuildNotice(SentText("x"), SentCopyTarget{.peer_account = "a", .group_id = "g"}));
}

// An edit we made goes to our other devices as a copy, carrying its own send time (the time judged where it arrives).
TEST(SentCopyTest, AnEditIsCopiedWithItsTargetTextAndSendTime) {
  ThreadMessage edit = SentText("see you at 9");
  edit.id = "edit-1";
  edit.content_type = ChatContentType::Annotation;
  edit.target_message_id = "m-1";
  edit.payload_json = BuildEditPayloadJson("m-1", "see you at 9");
  ASSERT_TRUE(sent_copy::Mirrored(edit));
  auto notice = sent_copy::BuildNotice(edit, SentCopyTarget{.peer_account = "account:bob"});
  ASSERT_TRUE(notice);
  auto copy = sent_copy::Parse(OverTheWire(*notice));
  ASSERT_TRUE(copy && copy->has_value());
  const ThreadMessage& read = (*copy)->message;
  EXPECT_TRUE(IsEditAnnotation(read));
  EXPECT_EQ(read.target_message_id, std::optional<std::string>("m-1"));
  EXPECT_EQ(EditTextOf(read), std::optional<std::string>("see you at 9"));
  EXPECT_EQ(read.timestamp, 1'761'235'200'000);
}

TEST(SentCopyTest, OtherSystemMessagesAreNotCopiesAndBrokenOnesAreRefused) {
  ThreadMessage device_list;
  device_list.content_type = ChatContentType::System;
  device_list.payload_json = R"({"control_type":"device_list"})";
  auto other = sent_copy::Parse(device_list);
  ASSERT_TRUE(other);
  EXPECT_FALSE(other->has_value());

  ThreadMessage broken = device_list;
  broken.payload_json =
      R"({"control_type":"sent_copy","detail":"{\"to_account\":\"account:bob\",\"message_id\":\"m\",\"row_b64\":\"\"}"})";
  EXPECT_FALSE(sent_copy::Parse(broken)) << "no content";
}

} // namespace
} // namespace pp::messaging
