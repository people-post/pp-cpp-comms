// The holders' step of the fetch ladder (FetchFromHolders, projects/file-delivery fd5): the holders in order, one not
// reachable skipped; a chunk a holder lost is taken from the next, the chunks checked so far kept. The ladder
// (FetchAttachmentCiphertext) takes a holder before the link, and every version 2 source is checked against the
// blob's id.
#include "messaging/attachments/AttachmentFetch.h"
#include "messaging/attachments/HolderFetch.h"

#include "content/testing/InMemoryStoreRelay.h"
#include "core/net/testing/FakeRelaySigner.h"

#include <gtest/gtest.h>

#include <map>
#include <memory>
#include <string>
#include <vector>
#include "messaging/types/Names.h"

namespace pp::messaging {
namespace {

constexpr int64_t kNow = 1'800'000'000'000;
const std::string kSender = "account:sender";
const std::string kReader = "account:reader";

RelayId Relay(const uint8_t fill) {
  return *RelayId::FromRaw(std::vector<uint8_t>(kRelayIdBytes, fill));
}

std::vector<uint8_t> Sealed(const uint64_t length) {
  std::vector<uint8_t> out(length);
  for (uint64_t k = 0; k < length; ++k) {
    out[k] = static_cast<uint8_t>((k * 11 + 3) % 251);
  }
  return out;
}

class HolderFetchTest : public ::testing::Test {
protected:
  std::shared_ptr<content::testing::InMemoryStoreRelay> Node(const uint8_t fill) {
    auto relay = content::testing::InMemoryStoreRelay::Make();
    relay->Register(kSender);
    relay->Register(kReader);
    relays_[Relay(fill)] = relay;
    return relay;
  }
  NodeStoreLookup Stores() {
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
                                         .account_id = kReader,
                                         .sign = test::FakeRelaySigner(),
                                         .now_ms = [] { return kNow; }});
    };
  }
  ContentRef Reference(const std::vector<uint8_t>& sealed, std::vector<RelayId> holders) const {
    ContentRef fields;
    fields.version = kContentRefVersion2;
    fields.blob_id = BlobId::Of(sealed);
    fields.blob_length = sealed.size();
    fields.holders = std::move(holders);
    return fields;
  }

  std::map<RelayId, std::shared_ptr<content::testing::InMemoryStoreRelay>> relays_;
};

TEST_F(HolderFetchTest, TheHoldersInOrderOneNotReachableSkipped) {
  const std::vector<uint8_t> sealed = Sealed(2 * kBlobChunkBytes + 100);
  Node(2)->Seed(kSender, sealed, kNow + 1000);
  auto got = FetchFromHolders(Reference(sealed, {Relay(1), Relay(2)}), Stores());
  ASSERT_TRUE(got) << got.error().message;
  EXPECT_EQ(*got, sealed);

  ContentRef v1;
  EXPECT_FALSE(FetchFromHolders(v1, Stores())) << "version 1 names no holder";
}

TEST_F(HolderFetchTest, AChunkOneHolderLostComesFromTheNextAlone) {
  const std::vector<uint8_t> sealed = Sealed(3 * kBlobChunkBytes + 7);
  const ContentRef fields = Reference(sealed, {Relay(1), Relay(2)});
  auto first = Node(1);
  first->Seed(kSender, sealed, kNow + 1000);
  first->Damage(fields.blob_id, 1);
  auto second = Node(2);
  second->Seed(kSender, sealed, kNow + 1000);
  auto got = FetchFromHolders(fields, Stores());
  ASSERT_TRUE(got) << got.error().message;
  EXPECT_EQ(*got, sealed);
  EXPECT_EQ(second->GetsOpened(), 1);
}

TEST_F(HolderFetchTest, TheLadderTakesAHolderBeforeTheLinkAndChecksTheBlob) {
  const std::vector<uint8_t> sealed = Sealed(kBlobChunkBytes + 5);
  Node(1)->Seed(kSender, sealed, kNow + 1000);
  ContentRef fields = Reference(sealed, {Relay(1)});
  fields.url = "https://files.invalid/never-asked";
  fields.byte_length = 10 * 1024 * 1024; // large: the sender's device is not asked
  AttachmentFetchContext context;
  context.node_stores = Stores();
  context.source = std::make_shared<std::atomic<AttachmentFetchSource>>(AttachmentFetchSource::None);
  EXPECT_TRUE(CanFetchAttachment(fields, context));
  auto got = FetchAttachmentCiphertext(fields, context);
  ASSERT_TRUE(got) << got.error().message;
  EXPECT_EQ(*got, sealed);
  EXPECT_EQ(context.source->load(), AttachmentFetchSource::Node);

  EXPECT_TRUE(IsTheReferencedBlob(fields, sealed));
  std::vector<uint8_t> other = sealed;
  other[3] ^= 1;
  EXPECT_FALSE(IsTheReferencedBlob(fields, other));
  EXPECT_FALSE(IsTheReferencedBlob(fields, std::vector<uint8_t>(sealed.begin(), sealed.end() - 1)));
  ContentRef v1;
  EXPECT_TRUE(IsTheReferencedBlob(v1, other)) << "version 1 names no blob";
}

} // namespace
} // namespace pp::messaging
