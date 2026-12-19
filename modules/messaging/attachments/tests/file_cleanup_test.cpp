// Cleanup over node copies (projects/file-delivery fd7, FD010): our holds end at each holder by blob id; the quota
// recovery finds, from the rows, our version 2 files whose deleted relay file was their HTTPS copy.
#include "messaging/attachments/AttachmentFetchWorkflow.h"
#include "messaging/attachments/FileCopies.h"

#include "content/testing/InMemoryStoreRelay.h"
#include "conversation/testing/InMemoryConversationStore.h"
#include "core/net/testing/FakeRelaySigner.h"
#include "delivery/ChatPayloadCodec.h"

#include <gtest/gtest.h>

#include <map>
#include <memory>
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
  void Post(const std::string& id, const ContentRef& fields, const std::string& sender = kLocalSelfContactId) {
    ThreadMessage message;
    message.id = id;
    message.thread_id = "t1";
    message.sender_contact_id = sender;
    message.content_type = ChatContentType::Attachment;
    message.payload_json = ChatPayloadCodec::AttachmentFieldsToJson(fields);
    message.timestamp = 1000;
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

} // namespace
} // namespace pp::messaging
