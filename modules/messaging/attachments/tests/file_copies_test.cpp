// A send's copies (UploadFileCopies, projects/file-delivery DESIGN.md § Uploads): version 1 or no holder is the HTTPS
// copy alone; the node alone falls to HTTPS when it fails; node and HTTPS side by side, the node counting only within
// its grace (else stopped, its hold released); a failed HTTPS copy keeps a finished node hold; a holder an earlier try
// filled is not uploaded to again.
#include "messaging/attachments/FileCopies.h"

#include "content/testing/InMemoryStoreRelay.h"
#include "core/net/testing/FakeRelaySigner.h"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>
#include "messaging/types/Names.h"

namespace pp::messaging {
namespace {

constexpr int64_t kNow = 1'800'000'000'000;
const std::string kUs = "account:us";

RelayId Holder() {
  return *RelayId::FromRaw(std::vector<uint8_t>(kRelayIdBytes, 9));
}

class FileCopiesTest : public ::testing::Test {
protected:
  void SetUp() override {
    relay_->Register(kUs);
    dir_ = std::filesystem::temp_directory_path() /
           ("pp_file_copies_" + std::to_string(reinterpret_cast<uintptr_t>(this)));
    std::filesystem::create_directories(dir_);
    path_ = dir_ / "cipher";
    bytes_.resize(3 * 1024 * 1024 + 17);
    for (size_t k = 0; k < bytes_.size(); ++k) {
      bytes_[k] = static_cast<uint8_t>((k * 13) % 251);
    }
    std::ofstream(path_, std::ios::binary)
        .write(reinterpret_cast<const char*>(bytes_.data()), static_cast<std::streamsize>(bytes_.size()));
    tree_ = BlobTreeOfFile(path_).value();
    ASSERT_EQ(tree_->byte_length(), bytes_.size());
    node_.store = [this](const RelayId& relay_id) -> std::shared_ptr<content::NodeRelayStore> {
      if (relay_id != Holder() || unreachable_) {
        return nullptr;
      }
      return std::make_shared<content::NodeRelayStore>(
          content::NodeRelayStore::Parts{.relay_id = relay_id,
                                         .transport = relay_->Transport(),
                                         .audience = std::make_shared<FixedRelayAudience>("12D3KooWNodeRelay"),
                                         .opener = relay_->Opener(),
                                         .account_id = kUs,
                                         .sign = test::FakeRelaySigner(),
                                         .now_ms = [] { return kNow; }});
    };
    node_.run_beside = [this](std::function<void()> job) { beside_ = std::thread(std::move(job)); };
    node_.min_grace = std::chrono::milliseconds(2000);
  }
  void TearDown() override {
    if (beside_.joinable()) {
      beside_.join();
    }
    std::filesystem::remove_all(dir_);
  }

  FileSendPlan Plan(const bool https) const {
    return FileSendPlan{.version2 = true, .holder = Holder(), .https = https, .hold_until = kNow + 1000};
  }
  FileCopiesResult Upload(const FileSendPlan& plan, const std::vector<RelayId>& held = {}) {
    return UploadFileCopies(plan, *tree_, path_, held, https_, node_, {});
  }

  std::shared_ptr<content::testing::InMemoryStoreRelay> relay_ = content::testing::InMemoryStoreRelay::Make();
  std::filesystem::path dir_;
  std::filesystem::path path_;
  std::vector<uint8_t> bytes_;
  std::optional<BlobTree> tree_;
  NodeCopyPorts node_;
  std::thread beside_;
  bool unreachable_ = false;
  int https_uploads_ = 0;
  std::function<Roe<RelayFileUpload>()> https_ = [this]() -> Roe<RelayFileUpload> {
    ++https_uploads_;
    return RelayFileUpload{.blob_id = "f1", .url = "https://files.example/f1"};
  };
};

TEST_F(FileCopiesTest, VersionOneOrNoHolderIsTheHttpsCopyAlone) {
  FileCopiesResult v1 = Upload(FileSendPlan{});
  ASSERT_TRUE(v1.https);
  EXPECT_TRUE(v1.holders.empty());
  FileCopiesResult no_holder = Upload(FileSendPlan{.version2 = true});
  ASSERT_TRUE(no_holder.https);
  EXPECT_EQ(https_uploads_, 2);
  EXPECT_FALSE(relay_->HasWhole(tree_->id()));
}

TEST_F(FileCopiesTest, TheNodeAloneHoldsTheBlobAndItsFailureFallsToHttps) {
  FileCopiesResult alone = Upload(Plan(false));
  EXPECT_FALSE(alone.error);
  EXPECT_FALSE(alone.https);
  EXPECT_EQ(alone.holders, std::vector<RelayId>{Holder()});
  EXPECT_TRUE(relay_->Holds(kUs, tree_->id()));
  EXPECT_EQ(relay_->BytesOf(tree_->id()), bytes_);
  EXPECT_EQ(https_uploads_, 0);

  relay_->RefuseNextHold(403, "quota_exceeded");
  FileCopiesResult refused = Upload(Plan(false));
  // The blob is held already (the same bytes): the refusal is a node failure all the same.
  ASSERT_TRUE(refused.https);
  EXPECT_TRUE(refused.holders.empty());
  unreachable_ = true;
  FileCopiesResult off = Upload(Plan(false));
  ASSERT_TRUE(off.https) << "the node not reachable: HTTPS at once";
  EXPECT_EQ(https_uploads_, 2);
}

TEST_F(FileCopiesTest, NodeAndHttpsSideBySideBothCount) {
  FileCopiesResult both = Upload(Plan(true));
  EXPECT_FALSE(both.error);
  ASSERT_TRUE(both.https);
  EXPECT_EQ(both.holders, std::vector<RelayId>{Holder()});
  EXPECT_TRUE(relay_->Holds(kUs, tree_->id()));
}

TEST_F(FileCopiesTest, ANodeUploadPastItsGraceIsLeftOutAndItsHoldReleased) {
  node_.min_grace = std::chrono::milliseconds(10);
  node_.run_beside = [this](std::function<void()> job) {
    beside_ = std::thread([job = std::move(job)]() {
      std::this_thread::sleep_for(std::chrono::milliseconds(200)); // still going when HTTPS is done
      job();
    });
  };
  FileCopiesResult late = Upload(Plan(true));
  ASSERT_TRUE(late.https);
  EXPECT_TRUE(late.holders.empty()) << "past its grace: not a holder";
  beside_.join();
  EXPECT_FALSE(relay_->Holds(kUs, tree_->id())) << "the hold it took is released";
}

TEST_F(FileCopiesTest, AFailedHttpsCopyKeepsAFinishedNodeHoldForTheRetry) {
  https_ = [this]() -> Roe<RelayFileUpload> {
    ++https_uploads_;
    return Error("files relay down");
  };
  FileCopiesResult failed = Upload(Plan(true));
  ASSERT_TRUE(failed.error);
  EXPECT_EQ(failed.holders, std::vector<RelayId>{Holder()});
  beside_.join();
  const uint64_t written = relay_->ChunksWritten();

  https_ = [this]() -> Roe<RelayFileUpload> {
    ++https_uploads_;
    return RelayFileUpload{.blob_id = "f2", .url = "https://files.example/f2"};
  };
  FileCopiesResult retried = Upload(Plan(true), failed.holders);
  ASSERT_TRUE(retried.https);
  EXPECT_EQ(retried.holders, std::vector<RelayId>{Holder()});
  EXPECT_EQ(relay_->ChunksWritten(), written) << "held already: no upload again";
}

} // namespace
} // namespace pp::messaging
