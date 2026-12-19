// A staged send under the sender's rule (projects/file-delivery fd4): version 2 carries the staged ciphertext's blob
// id and size and the node it was put on, beside the HTTPS link; the node alone makes no HTTPS copy; version 1 is
// today's; a failed HTTPS copy keeps the node's hold in the staged record, and a retry whose readers no longer read
// version 2 releases it and sends version 1.
#include "messaging/attachments/AttachmentClient.h"

#include "content/testing/InMemoryStoreRelay.h"
#include "core/crypto/CryptoConstants.h"
#include "core/error/AppError.h"
#include "core/net/testing/FakeRelaySigner.h"
#include "core/net/testing/MockOrgBackendClients.h"
#include "core/people/IdentityStore.h"
#include "common/Utilities.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <memory>
#include <string>
#include <vector>
#include "messaging/types/Names.h"

namespace pp::messaging {
namespace {

constexpr int64_t kNow = 1'800'000'000'000;

ByteVector TestDek() {
  ByteVector dek(kDataEncryptionKeySize);
  for (size_t i = 0; i < dek.size(); ++i) {
    dek[i] = static_cast<uint8_t>(0x50 + i);
  }
  return dek;
}

RelayId Holder() {
  return *RelayId::FromRaw(std::vector<uint8_t>(kRelayIdBytes, 9));
}

class AttachmentVersion2SendTest : public ::testing::Test {
protected:
  void SetUp() override {
    dir_ = std::filesystem::temp_directory_path() / ("pp_attachment_v2_" + util::GenerateUuid());
    std::filesystem::create_directories(dir_);
    identity_ = std::make_unique<IdentityStore>(dir_.string(), "test");
    ASSERT_TRUE(identity_->SetDek(TestDek()));
    ASSERT_TRUE(identity_->LoadOrCreate());
    LocalIdentity updated = *identity_->Get();
    updated.registered = true;
    ASSERT_TRUE(identity_->Update(updated));
    account_ = updated.account_id;
    relay_->Register(account_);
    store_ = std::make_unique<OutgoingAttachmentStore>(dir_.string(), "profile-1");
    group_.id = "thread-group";
    group_.kind = ThreadKind::Group;
    group_.channel = ThreadChannel::E2e;
    group_.group_id = "g1";
  }
  void TearDown() override {
    store_.reset();
    identity_.reset();
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
  }

  ChatAttachmentUploadOptions Options() {
    ChatAttachmentUploadOptions options;
    options.thread = group_;
    options.thread_id = group_.id;
    options.outgoing = store_.get();
    options.dek = TestDek();
    options.on_staged = [this](const OutgoingAttachmentRecord& record) { staged_ = record; };
    options.plan = [this](uint64_t) { return plan_; };
    options.node.store = [this](const RelayId& relay_id) {
      return std::make_shared<content::NodeRelayStore>(
          content::NodeRelayStore::Parts{.relay_id = relay_id,
                                         .transport = relay_->Transport(),
                                         .audience = std::make_shared<FixedRelayAudience>("12D3KooWNodeRelay"),
                                         .opener = relay_->Opener(),
                                         .account_id = account_,
                                         .sign = test::FakeRelaySigner(),
                                         .now_ms = [] { return kNow; }});
    };
    return options;
  }
  Roe<ContentRef> Upload() {
    Roe<ContentRef> result = Error("not called");
    UploadChatAttachmentAsync(blob_, *identity_, std::vector<uint8_t>(3000, 0x42), "photo.jpg", "", Options(),
                              [&result](Roe<ContentRef> value) { result = std::move(value); });
    return result;
  }
  Roe<ContentRef> Resume() {
    auto record = store_->Load(staged_.id, TestDek());
    if (!record) {
      return record.error();
    }
    Roe<ContentRef> result = Error("not called");
    ResumeChatAttachmentAsync(blob_, *identity_, *record, Options(),
                              [&result](Roe<ContentRef> value) { result = std::move(value); });
    return result;
  }
  BlobId StagedBlobId() const { return BlobTreeOfFile(store_->CipherPath(staged_.id)).value().id(); }

  std::filesystem::path dir_;
  std::unique_ptr<IdentityStore> identity_;
  std::string account_;
  std::unique_ptr<OutgoingAttachmentStore> store_;
  Thread group_;
  std::shared_ptr<MockBlobClient> blob_ = std::make_shared<MockBlobClient>();
  std::shared_ptr<content::testing::InMemoryStoreRelay> relay_ = content::testing::InMemoryStoreRelay::Make();
  OutgoingAttachmentRecord staged_;
  FileSendPlan plan_;
};

TEST_F(AttachmentVersion2SendTest, VersionTwoCarriesTheBlobAndItsNodeBesideTheLink) {
  plan_ = FileSendPlan{.version2 = true, .holder = Holder(), .https = true, .hold_until = kNow + 1000};
  const BlobId expected = [&]() {
    auto fields = Upload();
    EXPECT_TRUE(fields) << fields.error().message;
    EXPECT_TRUE(fields->IsVersion2());
    EXPECT_FALSE(fields->url.empty());
    EXPECT_EQ(fields->holders, std::vector<RelayId>{Holder()});
    EXPECT_EQ(fields->blob_length, staged_.cipher_bytes);
    return fields->blob_id;
  }();
  EXPECT_EQ(expected, StagedBlobId());
  EXPECT_TRUE(relay_->Holds(account_, expected));
  auto record = store_->Load(staged_.id, TestDek());
  ASSERT_TRUE(record);
  EXPECT_TRUE(record->delivered);
  EXPECT_EQ(record->fields.holders, std::vector<RelayId>{Holder()}) << "kept for a resend of the same message";
}

TEST_F(AttachmentVersion2SendTest, TheNodeAloneMakesNoHttpsCopyAndVersionOneIsTodays) {
  plan_ = FileSendPlan{.version2 = true, .holder = Holder(), .https = false, .hold_until = kNow + 1000};
  auto alone = Upload();
  ASSERT_TRUE(alone) << alone.error().message;
  EXPECT_TRUE(alone->url.empty());
  EXPECT_EQ(alone->holders, std::vector<RelayId>{Holder()});
  EXPECT_TRUE(blob_->CompletedFileIds().empty());

  plan_ = FileSendPlan{};
  auto v1 = Upload();
  ASSERT_TRUE(v1) << v1.error().message;
  EXPECT_FALSE(v1->IsVersion2());
  EXPECT_TRUE(v1->holders.empty());
  EXPECT_FALSE(v1->url.empty());
}

TEST_F(AttachmentVersion2SendTest, AFailedLinkKeepsTheNodesHoldAndARetryOnVersionOneReleasesIt) {
  plan_ = FileSendPlan{.version2 = true, .holder = Holder(), .https = true, .hold_until = kNow + 1000};
  blob_->SetPutError(AppError::Blob(Err::Blob::Unavailable, "Blob PUT failed with status 503"));
  ASSERT_FALSE(Upload());
  const BlobId id = StagedBlobId();
  EXPECT_TRUE(relay_->Holds(account_, id));
  auto kept = store_->Load(staged_.id, TestDek());
  ASSERT_TRUE(kept);
  EXPECT_TRUE(kept->fields.IsVersion2());
  EXPECT_EQ(kept->fields.holders, std::vector<RelayId>{Holder()}) << "the finished hold, kept for the retry";

  blob_->ClearPutError();
  plan_ = FileSendPlan{}; // a reader went back to an older app
  auto retried = Resume();
  ASSERT_TRUE(retried) << retried.error().message;
  EXPECT_FALSE(retried->IsVersion2());
  EXPECT_TRUE(retried->holders.empty());
  EXPECT_FALSE(relay_->Holds(account_, id)) << "the hold no message points at is released";
}

} // namespace
} // namespace pp::messaging
