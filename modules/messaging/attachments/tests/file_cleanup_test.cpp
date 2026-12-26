// Cleanup over node copies (projects/file-delivery fd7, FD010): our holds end at each holder by blob id; the quota
// recovery finds, from the rows, our version 2 files whose deleted relay file was their HTTPS copy.
#include "messaging/attachments/AttachmentFetchWorkflow.h"
#include "messaging/attachments/FileCopies.h"

#include "content/RelayFile.h"
#include "content/testing/InMemoryStoreRelay.h"
#include "conversation/testing/InMemoryConversationStore.h"
#include "core/net/testing/FakeRelaySigner.h"
#include "delivery/ChatPayloadCodec.h"

#include <gtest/gtest.h>

#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include "messaging/types/Names.h"

namespace pp::messaging {
namespace {

constexpr int64_t kNow = 1'800'000'000'000;
const std::string kUs = "account:sender";

RelayId Relay(const uint8_t fill) {
  return *RelayId::FromRaw(std::vector<uint8_t>(kRelayIdBytes, fill));
}

std::vector<uint8_t> Sealed(const uint8_t seed) {
  std::vector<uint8_t> out(kBlobChunkBytes + 3);
  for (size_t k = 0; k < out.size(); ++k) {
    out[k] = static_cast<uint8_t>(k * 3 + seed);
  }
  return out;
}

ContentRef Version2(const std::vector<uint8_t>& sealed, std::vector<RelayId> holders, std::string url) {
  ContentRef fields;
  fields.version = kContentRefVersion2;
  fields.mime = "application/octet-stream";
  fields.filename = "f.bin";
  fields.content_hash = std::vector<uint8_t>(32, sealed[0]);
  fields.content_key = std::vector<uint8_t>(32, 7);
  fields.blob_nonce = std::vector<uint8_t>(24, 9);
  fields.byte_length = sealed.size() - 16;
  fields.blob_id = BlobId::Of(sealed);
  fields.blob_length = sealed.size();
  fields.holders = std::move(holders);
  fields.url = std::move(url);
  return fields;
}

std::string LinkTo(const std::string& relay_blob_id) {
  return "https://relay.invalid/api/relay/v1/blob/" + relay_blob_id + "/download?t=token";
}

class FileCleanupTest : public ::testing::Test {
protected:
  std::shared_ptr<content::testing::InMemoryStoreRelay> Node(const uint8_t fill) {
    auto relay = content::testing::InMemoryStoreRelay::Make();
    relay->Register(kUs);
    relays_[Relay(fill)] = relay;
    return relay;
  }
  std::function<std::shared_ptr<content::NodeRelayStore>(const RelayId&)> Stores() {
    return [this](const RelayId& relay_id) -> std::shared_ptr<content::NodeRelayStore> {
      const auto it = relays_.find(relay_id);
      if (it == relays_.end()) {
        return nullptr;
      }
      return std::make_shared<content::NodeRelayStore>(
          content::NodeRelayStore::Parts{.relay_id = relay_id,
                                         .transport = it->second->Transport(),
                                         .audience = std::make_shared<FixedRelayAudience>("12D3KooWNodeRelay"),
                                         .opener = it->second->Opener(),
                                         .account_id = kUs,
                                         .sign = test::FakeRelaySigner(),
                                         .now_ms = [] { return kNow; }});
    };
  }
  void Post(const std::string& id, const ContentRef& fields, const std::string& sender = kLocalSelfContactId,
            const int64_t timestamp = 1000, const std::string& thread_id = "t1") {
    ThreadMessage message;
    message.id = id;
    message.thread_id = thread_id;
    message.sender_contact_id = sender;
    message.content_type = ChatContentType::Attachment;
    message.payload_json = ChatPayloadCodec::AttachmentFieldsToJson(fields);
    message.timestamp = timestamp;
    ASSERT_TRUE(threads_.AppendMessage(message));
  }

  std::map<RelayId, std::shared_ptr<content::testing::InMemoryStoreRelay>> relays_;
  InMemoryConversationStore threads_;
};

TEST_F(FileCleanupTest, OurHoldsEndAtEachHolderByBlobId) {
  const std::vector<uint8_t> sealed = Sealed(1);
  auto first = Node(1);
  auto second = Node(2);
  first->Seed(kUs, sealed, kNow + 1000);
  second->Seed(kUs, sealed, kNow + 1000);
  const ContentRef fields = Version2(sealed, {Relay(1), Relay(3), Relay(2)}, "");
  ReleaseNodeHolds(Stores(), fields);
  EXPECT_FALSE(first->Holds(kUs, fields.blob_id));
  EXPECT_FALSE(second->Holds(kUs, fields.blob_id)) << "a holder not reachable does not stop the others";

  ContentRef v1 = fields;
  v1.version = 1;
  second->Seed(kUs, sealed, kNow + 1000);
  ReleaseNodeHolds(Stores(), v1);
  EXPECT_TRUE(second->Holds(kUs, fields.blob_id)) << "version 1 names no hold";
}

TEST_F(FileCleanupTest, TheQuotaRecoveryFindsOurHeldFilesByTheirRelayCopy) {
  Thread thread;
  thread.id = "t1";
  thread.kind = ThreadKind::Direct;
  ASSERT_TRUE(threads_.UpsertThread(thread));
  const ContentRef ours = Version2(Sealed(1), {Relay(1)}, LinkTo("rb1"));
  Post("ours", ours);
  Post("theirs", Version2(Sealed(2), {Relay(1)}, LinkTo("rb1")), "account:peer");
  Post("no-holder", Version2(Sealed(3), {}, LinkTo("rb1")));
  Post("other-file", Version2(Sealed(4), {Relay(1)}, LinkTo("rb2")));

  AttachmentFetchWorkflow workflow;
  std::vector<ContentRef> held = workflow.OurHeldFilesWithRelayCopy(threads_, "rb1");
  ASSERT_EQ(held.size(), 1u);
  EXPECT_EQ(held[0].blob_id, ours.blob_id);
  EXPECT_EQ(held[0].holders, ours.holders);
  EXPECT_TRUE(workflow.OurHeldFilesWithRelayCopy(threads_, "").empty());
}

// Before a person deletes what the relay lists: which of those files our messages name, and what they say is there.
TEST_F(FileCleanupTest, WhatTheRelayListsIsHeldAgainstOurOwnMessages) {
  constexpr int64_t kDay = 24LL * 60 * 60 * 1000;
  for (const char* id : {"t1", "t2"}) {
    Thread thread;
    thread.id = id;
    thread.kind = ThreadKind::Direct;
    ASSERT_TRUE(threads_.UpsertThread(thread));
  }
  const std::string base = "https://relay.invalid/api/relay";
  const auto file = [](const std::string& name, const uint64_t bytes, const std::string& url) {
    ContentRef fields = Version2(Sealed(1), {}, url);
    fields.filename = name;
    fields.byte_length = bytes;
    return fields;
  };
  Post("first", file("a.pdf", 100, LinkTo("a")), kLocalSelfContactId, kNow - 6 * kDay);
  Post("sent-on", file("a.pdf", 100, LinkTo("a")), kLocalSelfContactId, kNow - 2 * kDay, "t2");
  Post("small", file("b.jpg", 20, LinkTo("b")), kLocalSelfContactId, kNow - kDay);
  Post("old", file("c.jpg", 3000, LinkTo("c")), kLocalSelfContactId, kNow - 8 * kDay);
  Post("theirs", file("d.jpg", 5000, LinkTo("d")), "account:peer", kNow - kDay);
  Post("elsewhere", file("e.jpg", 7000, "https://other.invalid/api/relay/v1/blob/e/download?t=token"),
       kLocalSelfContactId, kNow - kDay);
  Post("direct", file("f.jpg", 9000, ""), kLocalSelfContactId, kNow - kDay);

  const auto record = [](const std::string& id, const uint64_t sealed, const std::string& made) {
    return RelayFileRecord{.blob_id = id, .status = "complete", .byte_length = sealed, .completed_at = made};
  };
  RelayFilesAsked asked{.relay_base = base};
  asked.listed.files = {record("b", 36, "2026-12-24"), record("nobody", 5016, "2026-12-20"),
                        record("a", 116, "2026-12-19")};
  asked.listed.usage = {.bytes_used = 9000, .quota_bytes = 10000};
  asked.blob_ids = {"b", "nobody", "a", "c", "d", "e", "again"};
  asked.needed_bytes = 1500;
  asked.placed_again = {{"direct", LinkTo("again")}, {"gone", LinkTo("x")}};
  asked.holds = [](const std::vector<uint8_t>& hash) { return hash == std::vector<uint8_t>(32, Sealed(1)[0]); };
  asked.speaks_for = [](const std::string& device) { return device == "unlinked-device"; };
  const auto ours = AttachmentFetchWorkflow::OurRelayFiles(threads_, asked, kNow);
  ASSERT_TRUE(ours) << ours.error().message;
  ASSERT_EQ(ours->files.size(), 7u);
  const auto& files = ours->files;
  EXPECT_EQ(files[0].blob_id, "b");
  EXPECT_EQ(files[0].message, (RelayFileMessage{.thread_id = "t1",
                                                .message_id = "small",
                                                .sent_at_ms = kNow - kDay,
                                                .filename = "b.jpg",
                                                .mime = "application/octet-stream",
                                                .bytes = 20,
                                                .messages = 1,
                                                .sender_device = std::nullopt,
                                                .content_hash = std::vector<uint8_t>(32, Sealed(1)[0])}));
  ASSERT_TRUE(files[0].relay);
  EXPECT_EQ(files[0].relay->byte_length, 36u) << "the relay's word, beside ours";
  EXPECT_TRUE(files[0].held_here);
  EXPECT_TRUE(files[0].can_place_again);
  EXPECT_FALSE(files[1].message) << "no message of ours names it";
  ASSERT_TRUE(files[1].relay);
  EXPECT_EQ(files[1].relay->completed_at, "2026-12-20") << "and still what the relay says of it";
  EXPECT_FALSE(files[1].held_here);
  ASSERT_TRUE(files[2].message);
  EXPECT_EQ(files[2].message->message_id, "sent-on") << "the newest of the two";
  EXPECT_EQ(files[2].message->thread_id, "t2");
  EXPECT_EQ(files[2].message->messages, 2u);
  ASSERT_TRUE(files[3].message) << "older than the relay keeps one, and still named";
  EXPECT_FALSE(files[3].relay) << "the relay does not list it";
  EXPECT_FALSE(files[4].message) << "someone else's file";
  EXPECT_FALSE(files[5].message) << "the same id at another relay";
  ASSERT_TRUE(files[6].message);
  EXPECT_EQ(files[6].message->message_id, "direct");
  EXPECT_TRUE(files[6].placed_again);
  EXPECT_FALSE(files[0].placed_again);
  EXPECT_EQ(ours->needed_bytes, 1500u);
  EXPECT_EQ(ours->bytes_to_free, 500u);

  EXPECT_EQ(ours->sent, 2u) << "a (once) and b: within the week, at this relay";
  EXPECT_EQ(ours->sent_bytes, 120u);
  EXPECT_EQ(ours->oldest_sent_at_ms, kNow - 2 * kDay) << "a's link was sent last two days ago";
}

// None asked about: every file the relay lists, the oldest first. Whether a file can be placed again for who asks goes by
// who holds it and which device of ours the ask comes to.
TEST_F(FileCleanupTest, EveryFileListedAndWhichCanBePlacedAgain) {
  Thread thread;
  thread.id = "t1";
  thread.kind = ThreadKind::Direct;
  ASSERT_TRUE(threads_.UpsertThread(thread));
  const auto post = [this](const std::string& id, const uint8_t seed, const std::optional<std::string>& device) {
    ThreadMessage message;
    message.id = id;
    message.thread_id = "t1";
    message.sender_contact_id = kLocalSelfContactId;
    message.content_type = ChatContentType::Attachment;
    message.payload_json = ChatPayloadCodec::AttachmentFieldsToJson(Version2(Sealed(seed), {}, LinkTo(id)));
    message.timestamp = kNow;
    message.sender_device = device;
    ASSERT_TRUE(threads_.AppendMessage(message));
  };
  post("here", 1, std::nullopt);
  post("not-held", 2, std::nullopt);
  post("sent-by-another", 1, "another-device");
  post("sent-by-one-gone", 1, "unlinked-device");
  RelayFilesAsked asked{.relay_base = "https://relay.invalid/api/relay"};
  asked.listed.usage.bytes_used = 9000;
  for (const char* id :
       {"sent-by-one-gone", "sent-by-another", "not-held", "here"}) { // newest first, as the relay lists
    asked.listed.files.push_back({.blob_id = id,
                                  .status = "complete",
                                  .completed_at = "2026-12-2" + std::to_string(9 - asked.listed.files.size())});
  }
  asked.holds = [](const std::vector<uint8_t>& hash) { return hash == std::vector<uint8_t>(32, Sealed(1)[0]); };
  asked.speaks_for = [](const std::string& device) { return device == "unlinked-device"; };
  const auto ours = AttachmentFetchWorkflow::OurRelayFiles(threads_, asked, kNow);
  ASSERT_TRUE(ours) << ours.error().message;
  std::vector<std::string> said;
  for (const RelayFilesOfOurs::File& file : ours->files) {
    said.push_back(file.blob_id + (file.held_here ? " held" : "") + (file.can_place_again ? " again" : ""));
  }
  EXPECT_EQ(said, (std::vector<std::string>{"here held again", "not-held", "sent-by-another held",
                                            "sent-by-one-gone held again"}));
  EXPECT_EQ(ours->bytes_to_free, 0u) << "the relay names no quota";
}

// The relay's numbers are its own word: whatever they are, what has to go is never less than it takes, and a list is read
// to the most one answer names.
TEST_F(FileCleanupTest, TheRelaysNumbersAreTakenAtTheirMost) {
  constexpr uint64_t kMost = std::numeric_limits<uint64_t>::max();
  struct Case {
    uint64_t used, quota, needed, to_free;
  };
  for (const Case& c : {Case{kMost, 1000, 1500, kMost}, Case{kMost, kMost, 1500, 1500},
                        Case{kMost - 10, kMost, 1500, 1490}, Case{5000, 1000, 0, 4000}, Case{400, 1000, 600, 0},
                        Case{400, 1000, 601, 1}, Case{0, 1000, kMost, kMost - 1000}}) {
    RelayFilesAsked asked{.relay_base = "https://relay.invalid/api/relay", .needed_bytes = c.needed};
    asked.listed.usage = {.bytes_used = c.used, .quota_bytes = c.quota};
    EXPECT_EQ(AttachmentFetchWorkflow::OurRelayFiles(threads_, asked, kNow)->bytes_to_free, c.to_free)
        << c.used << " of " << c.quota << ", " << c.needed << " needed";
  }
  RelayFilesAsked long_list{.relay_base = "https://relay.invalid/api/relay"};
  for (size_t n = 0; n < 3 * content::kRelayFileListCap; ++n) {
    long_list.listed.files.push_back({.blob_id = std::to_string(n), .status = "complete"});
  }
  EXPECT_EQ(AttachmentFetchWorkflow::OurRelayFiles(threads_, long_list, kNow)->files.size(),
            content::kRelayFileListCap);
}

// A chat that cannot be read: an error, and never a file said to be nobody's.
TEST_F(FileCleanupTest, AChatThatCannotBeReadIsAnErrorAndNotAnUnknownFile) {
  struct Unreadable : InMemoryConversationStore {
    Roe<std::vector<ThreadMessage>> GetMessagesPage(const std::string&, std::optional<int64_t>, size_t) const override {
      return Error("locked");
    }
  } store;
  Thread thread;
  thread.id = "t1";
  thread.kind = ThreadKind::Direct;
  ASSERT_TRUE(store.UpsertThread(thread));
  EXPECT_FALSE(AttachmentFetchWorkflow::OurRelayFiles(
      store, RelayFilesAsked{.relay_base = "https://relay.invalid/api/relay", .blob_ids = {"a"}}, kNow));
}

} // namespace
} // namespace pp::messaging
