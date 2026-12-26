// The sender's side of the file ask (FileAskAnswerer, projects/file-delivery fd6): only the device asked (or the main
// one for a device no longer listed) answers, and only a reader's ask about that file; no plaintext is `gone`; the
// file goes to a node the asker reaches (a hold of ours), else to our HTTPS relay; one re-share per message, reused;
// past the day's 20 re-shares or 500 MB, `busy` until the oldest ages out.
#include "messaging/attachments/FileAskAnswerer.h"
#include "messaging/attachments/FileOffers.h"

#include "content/RelayFile.h"
#include "content/testing/InMemoryStoreRelay.h"
#include "core/net/testing/FakeRelaySigner.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <vector>
#include "messaging/types/Names.h"

namespace pp::messaging {
namespace {

constexpr int64_t kNow = 1'800'000'000'000;
const std::string kUs = "account:sender";
const std::string kReader = "account:reader";

RelayId Relay(const uint8_t fill) {
  return *RelayId::FromRaw(std::vector<uint8_t>(kRelayIdBytes, fill));
}

std::vector<uint8_t> Sealed(const uint64_t length) {
  std::vector<uint8_t> out(length);
  for (uint64_t k = 0; k < length; ++k) {
    out[k] = static_cast<uint8_t>((k * 13 + 5) % 251);
  }
  return out;
}

class FileAskAnswererTest : public ::testing::Test {
protected:
  void SetUp() override {
    dir_ = std::filesystem::temp_directory_path() /
           ("file_ask_answerer_" + std::to_string(reinterpret_cast<uintptr_t>(this)));
    std::filesystem::create_directories(dir_);
    relay_->Register(kUs);
    sealed_ = Sealed(kBlobChunkBytes + 17);
    v2_.version = kContentRefVersion2;
    v2_.blob_id = BlobId::Of(sealed_);
    v2_.blob_length = sealed_.size();
    v2_.byte_length = sealed_.size() - 16;
    v1_.content_hash = std::vector<uint8_t>(32, 0x11);
    v1_.byte_length = 1000;
  }
  void TearDown() override {
    std::error_code ignored;
    std::filesystem::remove_all(dir_, ignored);
  }

  FileAskAnswerPorts Ports() {
    FileAskAnswerPorts ports;
    ports.answers = [](const std::string& to_device) { return to_device == "12D3KooWus"; };
    ports.asked_reference = [this](const FileAsk& ask, const std::string& asker) -> std::optional<ContentRef> {
      if (asker != kReader) {
        return std::nullopt;
      }
      if (ask.message_id.rfind("v1", 0) == 0) {
        return v1_;
      }
      return v2_;
    };
    ports.reseal = [this](const ContentRef&) -> Roe<std::filesystem::path> {
      if (!plaintext_kept_) {
        return Error("no plaintext");
      }
      const std::filesystem::path path = dir_ / ("sealed" + std::to_string(++reseals_));
      std::ofstream out(path, std::ios::binary);
      out.write(reinterpret_cast<const char*>(sealed_.data()), static_cast<std::streamsize>(sealed_.size()));
      return path;
    };
    ports.node_store = [this](const RelayId& relay_id) -> std::shared_ptr<content::NodeRelayStore> {
      if (relay_id != Relay(1)) {
        return nullptr; // not one we hold a registration on
      }
      return std::make_shared<content::NodeRelayStore>(
          content::NodeRelayStore::Parts{.relay_id = relay_id,
                                         .transport = relay_->Transport(),
                                         .audience = std::make_shared<FixedRelayAudience>("12D3KooWNodeRelay"),
                                         .opener = relay_->Opener(),
                                         .account_id = kUs,
                                         .sign = test::FakeRelaySigner(),
                                         .now_ms = [this] { return now_; }});
    };
    ports.https = [this](const std::filesystem::path& path, uint64_t bytes) -> Roe<RelayFileUpload> {
      ++https_uploads_;
      EXPECT_TRUE(std::filesystem::exists(path));
      EXPECT_EQ(bytes, sealed_.size());
      return RelayFileUpload{.blob_id = "b" + std::to_string(https_uploads_),
                             .url = "https://relay.invalid/f/" + std::to_string(https_uploads_)};
    };
    ports.send_offer = [this](const std::string& asker, const FileOffer& offer) -> Roe<void> {
      EXPECT_EQ(asker, kReader);
      offers_.push_back(offer);
      return {};
    };
    ports.now_ms = [this] { return now_; };
    return ports;
  }

  FileAsk Ask(const std::string& message_id, std::vector<std::string> nodes, const bool https = true) const {
    const ContentRef& fields = message_id.rfind("v1", 0) == 0 ? v1_ : v2_;
    return FileAsk{.message_id = message_id,
                   .file = AskedFileOf(fields),
                   .to_device = "12D3KooWus",
                   .from_device = "12D3KooWreader",
                   .can_https = https,
                   .can_nodes = std::move(nodes)};
  }

  std::filesystem::path dir_;
  std::shared_ptr<content::testing::InMemoryStoreRelay> relay_ = content::testing::InMemoryStoreRelay::Make();
  std::vector<uint8_t> sealed_;
  ContentRef v2_;
  ContentRef v1_;
  bool plaintext_kept_ = true;
  int reseals_ = 0;
  int https_uploads_ = 0;
  int64_t now_ = kNow;
  std::vector<FileOffer> offers_;
};

TEST_F(FileAskAnswererTest, OnlyTheDeviceAskedAnswersAReadersAskAboutThatFile) {
  FileAskAnswerer answerer(Ports());
  FileAsk to_sibling = Ask("m1", {});
  to_sibling.to_device = "12D3KooWsibling";
  answerer.Answer(to_sibling, kReader);
  answerer.Answer(Ask("m1", {}), "account:stranger");
  FileAsk other_file = Ask("m1", {});
  other_file.file = AskedFile{.blob_id = BlobId::Of(std::vector<uint8_t>{9}).ToString()};
  answerer.Answer(other_file, kReader);
  EXPECT_TRUE(offers_.empty());
  EXPECT_EQ(reseals_, 0);

  plaintext_kept_ = false;
  answerer.Answer(Ask("m1", {}), kReader);
  ASSERT_EQ(offers_.size(), 1u);
  EXPECT_EQ(offers_[0].result, FileOfferResult::Gone);
}

TEST_F(FileAskAnswererTest, ANodeTheAskerReachesHoldsItAndTheReShareIsReused) {
  FileAskAnswerer answerer(Ports());
  answerer.Answer(Ask("m1", {Relay(9).ToString(), Relay(1).ToString()}), kReader);
  ASSERT_EQ(offers_.size(), 1u);
  EXPECT_EQ(offers_[0].result, FileOfferResult::Node);
  EXPECT_EQ(offers_[0].relay_id, Relay(1).ToString()) << "the first the asker reaches that we hold a registration on";
  EXPECT_EQ(offers_[0].expires_at, kNow + content::kFileHoldMs);
  EXPECT_TRUE(relay_->Holds(kUs, v2_.blob_id));
  EXPECT_TRUE(relay_->HasWhole(v2_.blob_id));
  EXPECT_EQ(https_uploads_, 0);
  EXPECT_TRUE(answerer.PlacedOnHttps().empty()) << "at a node: nothing on our files relay";
  EXPECT_TRUE(std::filesystem::is_empty(dir_)) << "the sealed copy is removed";

  // The lane brings the ask again, or another member asks: the same re-share, nothing sealed again.
  answerer.Answer(Ask("m1", {Relay(1).ToString()}), kReader);
  ASSERT_EQ(offers_.size(), 2u);
  EXPECT_EQ(offers_[1], offers_[0]);
  EXPECT_EQ(reseals_, 1);

  // An asker who cannot reach that node gets the file on HTTPS.
  answerer.Answer(Ask("m1", {}), kReader);
  ASSERT_EQ(offers_.size(), 3u);
  EXPECT_EQ(offers_[2].result, FileOfferResult::Url);
  EXPECT_EQ(https_uploads_, 1);
  EXPECT_EQ(answerer.PlacedOnHttps(), (std::map<std::string, std::string>{{"m1", offers_[2].url}}));

  // Deleted for everyone: the re-share is handed back for its place to end, and not answered with again.
  std::optional<FileOffer> forgotten = answerer.Forget("m1");
  ASSERT_TRUE(forgotten);
  EXPECT_EQ(*forgotten, offers_[2]);
  EXPECT_TRUE(answerer.PlacedOnHttps().empty());
  EXPECT_FALSE(answerer.Forget("m1"));
}

TEST_F(FileAskAnswererTest, Version1GoesToHttpsAndNeitherPlaceCannotPlace) {
  FileAskAnswerer answerer(Ports());
  answerer.Answer(Ask("v1-m", {Relay(1).ToString()}), kReader);
  ASSERT_EQ(offers_.size(), 1u);
  EXPECT_EQ(offers_[0].result, FileOfferResult::Url) << "a version 1 file is offered an HTTPS place only";
  EXPECT_EQ(offers_[0].url, "https://relay.invalid/f/1");
  EXPECT_EQ(offers_[0].expires_at, kNow + content::kRelayFileLifetimeMs);
  EXPECT_FALSE(relay_->HasWhole(v2_.blob_id));

  relay_->SetOffline(true);
  answerer.Answer(Ask("m2", {Relay(1).ToString()}, /*https=*/false), kReader);
  ASSERT_EQ(offers_.size(), 2u);
  EXPECT_EQ(offers_[1].result, FileOfferResult::CannotPlace);
}

TEST_F(FileAskAnswererTest, PastTheDaysLimitsBusyUntilTheOldestAgesOut) {
  FileAskAnswerer answerer(Ports());
  for (int i = 0; i < FileAskAnswerer::kMaxResharesPerDay; ++i) {
    now_ = kNow + i * 1000;
    answerer.Answer(Ask("v1-" + std::to_string(i), {}), kReader);
  }
  ASSERT_EQ(offers_.size(), static_cast<size_t>(FileAskAnswerer::kMaxResharesPerDay));
  EXPECT_EQ(offers_.back().result, FileOfferResult::Url);
  now_ = kNow + 60'000;
  answerer.Answer(Ask("v1-late", {}), kReader);
  EXPECT_EQ(offers_.back().result, FileOfferResult::Busy);
  EXPECT_EQ(offers_.back().retry_after_s, (FileAskAnswerer::kDayMs - 60'000) / 1000);
  answerer.Answer(Ask("v1-0", {}), kReader);
  EXPECT_EQ(offers_.back().result, FileOfferResult::Url) << "a reused re-share is free";

  now_ = kNow + FileAskAnswerer::kDayMs;
  answerer.Answer(Ask("v1-late", {}), kReader);
  EXPECT_EQ(offers_.back().result, FileOfferResult::Url) << "the first of the day aged out";

  // The bytes: two re-shares of 300 MB do not fit one day.
  FileAskAnswerer bytes(Ports());
  v1_.byte_length = 300ULL * 1000 * 1000;
  now_ = kNow;
  bytes.Answer(Ask("v1-big-a", {}), kReader);
  EXPECT_EQ(offers_.back().result, FileOfferResult::Url);
  bytes.Answer(Ask("v1-big-b", {}), kReader);
  EXPECT_EQ(offers_.back().result, FileOfferResult::Busy);
}

} // namespace
} // namespace pp::messaging
