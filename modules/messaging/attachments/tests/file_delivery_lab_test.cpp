// File delivery's lab in process (projects/file-delivery fd8): a sender, readers on new and old apps, one node relay
// (the in-memory store relay, as the store's contract has it) and one HTTPS relay (a scripted server), through the
// pieces a send and a fetch run: the sender's rule, the copies, the fetch ladder, the file ask and its offer. Four
// scenes: new apps side by side (the node alone), an old app among them (version 1, HTTPS), a node off (the link, or
// the ask), and a replaced phone (the main device answers from what it holds, sealed again to the same blob).
#include "messaging/attachments/AttachmentFetch.h"
#include "messaging/attachments/FileAskAnswerer.h"
#include "messaging/attachments/FileCopies.h"
#include "messaging/attachments/FileOffers.h"
#include "messaging/attachments/FileSendRule.h"

#include "content/AttachmentContentCipher.h"
#include "content/testing/InMemoryStoreRelay.h"
#include "core/net/testing/FakeRelaySigner.h"
#include "core/sockets/testing/ScriptedHttpServer.h"
#include "common/Utilities.h"
#include "messaging/ChatAttachmentPrepare.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include "messaging/types/Names.h"

namespace pp::messaging {
namespace {

using pp::core::test::ScriptedHttpServer;

constexpr int64_t kNow = 1'800'000'000'000;
const std::string kSender = "account:sender";
const std::string kReader = "account:reader";

RelayId TheNode() {
  return *RelayId::FromRaw(std::vector<uint8_t>(kRelayIdBytes, 0x4e));
}

void WriteFile(const std::filesystem::path& path, const std::vector<uint8_t>& bytes) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

class FileDeliveryLab : public ::testing::Test {
protected:
  void SetUp() override {
    dir_ = std::filesystem::temp_directory_path() / ("pp_file_lab_" + util::GenerateUuid());
    std::filesystem::create_directories(dir_);
    plain_.resize(3 * kBlobChunkBytes + 1234);
    for (size_t k = 0; k < plain_.size(); ++k) {
      plain_[k] = static_cast<uint8_t>((k * 31 + 7) % 253);
    }
    auto prepared = PrepareChatAttachmentFromBytes(plain_, "lab.bin", "application/octet-stream", 200'000'000);
    ASSERT_TRUE(prepared) << prepared.error().message;
    fields_ = prepared->fields;
    sealed_ = prepared->ciphertext;
    cipher_path_ = dir_ / "staged";
    WriteFile(cipher_path_, sealed_);
    auto tree = BlobTreeOfFile(cipher_path_);
    ASSERT_TRUE(tree);
    tree_ = *tree;

    node_->Register(kSender);
    node_->Register(kReader);
    node_->limits.reach_checked_at = kNow - 60'000;
    server_.SetHandler([this](const ScriptedHttpServer::Request& request) {
      std::lock_guard lock(mutex_);
      const auto found = bodies_.find(request.target);
      if (found == bodies_.end()) {
        return ScriptedHttpServer::Reply{.status = 404, .headers = {}, .body = "{}"};
      }
      ++downloads_;
      return ScriptedHttpServer::Reply{.status = 200, .headers = {}, .body = found->second};
    });
  }
  void TearDown() override {
    std::error_code ignored;
    std::filesystem::remove_all(dir_, ignored);
  }

  /** The node's store as `account` sees it; null while the node is off for that account's view. */
  NodeStoreLookup StoreAs(const std::string& account) {
    return [this, account](const RelayId& relay_id) -> std::shared_ptr<content::NodeRelayStore> {
      if (relay_id != TheNode()) {
        return nullptr;
      }
      return std::make_shared<content::NodeRelayStore>(
          content::NodeRelayStore::Parts{.relay_id = relay_id,
                                         .transport = node_->Transport(),
                                         .audience = std::make_shared<FixedRelayAudience>("12D3KooWNodeRelay"),
                                         .opener = node_->Opener(),
                                         .account_id = account,
                                         .sign = test::FakeRelaySigner(),
                                         .now_ms = [] { return kNow; }});
    };
  }
  /** The HTTPS relay: the file kept at a link of its own. */
  Roe<RelayFileUpload> Upload(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::string body((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::lock_guard lock(mutex_);
    const std::string name = "/f/" + std::to_string(++uploads_);
    bodies_[name] = std::move(body);
    return RelayFileUpload{.blob_id = name, .url = server_.Origin() + name};
  }

  static FileReader NewApp(const DeliveryMode delivery = DeliveryMode::First) {
    return FileReader{.reads_v2 = true, .asks = true, .delivery = delivery, .node_relays = {TheNode()}};
  }
  static FileReader OldApp() { return FileReader{.node_relays = {TheNode()}}; }

  FileSendPlan Plan(std::vector<FileReader> readers) {
    FileSendFacts facts;
    facts.readers = std::move(readers);
    facts.own_reads_v2 = true;
    facts.our_node_relays = {TheNode()};
    facts.usage = [this](const RelayId& relay_id) -> std::optional<StoreUsage> {
      auto store = StoreAs(kSender)(relay_id);
      auto usage = store ? store->Usage() : Roe<StoreResult<StoreUsage>>(Error("off"));
      if (!usage || !usage->outcome.ok() || !usage->answer) {
        return std::nullopt;
      }
      return *usage->answer;
    };
    facts.blob_length = sealed_.size();
    facts.now_ms = kNow;
    return PlanFileSend(facts);
  }

  /** The sender's send by `plan`: the reference the message carries. */
  ContentRef Send(const FileSendPlan& plan) {
    ContentRef fields = fields_;
    if (!plan.version2) {
      auto uploaded = Upload(cipher_path_);
      fields.url = uploaded->url;
      return fields;
    }
    fields.version = kContentRefVersion2;
    fields.blob_id = tree_->id();
    fields.blob_length = tree_->byte_length();
    const NodeCopyPorts node{.store = StoreAs(kSender), .min_grace = std::chrono::milliseconds(1000)};
    FileCopiesResult copies = UploadFileCopies(
        plan, *tree_, cipher_path_, {}, [this]() { return Upload(cipher_path_); }, node, [] { return false; });
    EXPECT_FALSE(copies.error);
    fields.holders = copies.holders;
    fields.url = copies.https ? copies.https->url : "";
    return fields;
  }

  /** The reader's fetch (no peer: the sender's device is away), with the places offers gave. */
  Roe<std::vector<uint8_t>> Fetch(const ContentRef& fields, FileOfferBook* offers = nullptr) {
    AttachmentFetchContext context;
    context.node_stores = StoreAs(kReader);
    context.allow_local_cdn_for_test = true;
    if (offers != nullptr) {
      context.offered_places = [offers](const ContentRef& asked) { return offers->Places(AskedFileOf(asked), kNow); };
      context.offered_place_failed = [offers](const ContentRef& asked, const OfferedPlace& place) {
        offers->PlaceFailed(AskedFileOf(asked), place);
      };
    }
    return FetchAttachmentCiphertext(fields, context);
  }

  /** A device of the sender's account answering asks, `speaks_for` the devices it answers for. */
  FileAskAnswerPorts Answerer(std::function<bool(const std::string&)> speaks_for, const ContentRef& sent,
                              std::vector<FileOffer>& offers) {
    FileAskAnswerPorts ports;
    ports.answers = std::move(speaks_for);
    ports.asked_reference = [sent](const FileAsk&, const std::string& asker) -> std::optional<ContentRef> {
      return asker == kReader ? std::optional<ContentRef>(sent) : std::nullopt;
    };
    // Sealed again from what this device keeps: the plaintext, the reference's key and nonce.
    ports.reseal = [this](const ContentRef& fields) -> Roe<std::filesystem::path> {
      auto sealed = content::AttachmentContentCipher::EncryptWithNonce(fields.content_key, plain_, fields.blob_nonce);
      if (!sealed) {
        return sealed.error();
      }
      const std::filesystem::path path = dir_ / ("reshare-" + util::GenerateUuid());
      WriteFile(path, std::vector<uint8_t>(sealed->ciphertext.begin(), sealed->ciphertext.end()));
      return path;
    };
    ports.node_store = StoreAs(kSender);
    ports.https = [this](const std::filesystem::path& path, uint64_t) { return Upload(path); };
    ports.send_offer = [&offers](const std::string&, const FileOffer& offer) -> Roe<void> {
      offers.push_back(offer);
      return {};
    };
    ports.now_ms = [] { return kNow; };
    return ports;
  }

  static FileAsk AskFor(const ContentRef& fields, const std::string& to_device) {
    return FileAsk{.message_id = "m1",
                   .file = AskedFileOf(fields),
                   .to_device = to_device,
                   .from_device = "12D3KooWreader",
                   .can_https = true,
                   .can_nodes = {TheNode().ToString()}};
  }

  std::filesystem::path dir_;
  std::vector<uint8_t> plain_;
  ContentRef fields_;
  std::vector<uint8_t> sealed_;
  std::filesystem::path cipher_path_;
  std::optional<BlobTree> tree_;
  std::shared_ptr<content::testing::InMemoryStoreRelay> node_ = content::testing::InMemoryStoreRelay::Make();
  ScriptedHttpServer server_;
  std::mutex mutex_;
  std::map<std::string, std::string> bodies_;
  int uploads_ = 0;
  int downloads_ = 0;
};

TEST_F(FileDeliveryLab, NewAppsSideBySideTheNodeAlone) {
  const FileSendPlan plan = Plan({NewApp(), NewApp()});
  EXPECT_TRUE(plan.version2);
  EXPECT_EQ(plan.holder, TheNode());
  EXPECT_FALSE(plan.https) << "every reader asks, takes first delivery, and the node is direct";
  const ContentRef sent = Send(plan);
  EXPECT_TRUE(sent.url.empty());
  EXPECT_EQ(sent.holders, std::vector<RelayId>{TheNode()});
  EXPECT_EQ(uploads_, 0);
  EXPECT_TRUE(node_->Holds(kSender, sent.blob_id));

  auto got = Fetch(sent);
  ASSERT_TRUE(got) << got.error().message;
  EXPECT_EQ(*got, sealed_);
  EXPECT_EQ(downloads_, 0);
}

TEST_F(FileDeliveryLab, AnOldAppAmongThemKeepsVersion1OverHttps) {
  const FileSendPlan plan = Plan({NewApp(), OldApp()});
  EXPECT_FALSE(plan.version2) << "a reader on an older app: today's path for everyone";
  const ContentRef sent = Send(plan);
  EXPECT_FALSE(sent.IsVersion2());
  EXPECT_FALSE(sent.url.empty());
  EXPECT_FALSE(node_->HasWhole(tree_->id()));

  auto got = Fetch(sent); // both apps fetch the link alike
  ASSERT_TRUE(got) << got.error().message;
  EXPECT_EQ(*got, sealed_);
  EXPECT_EQ(downloads_, 1);
}

TEST_F(FileDeliveryLab, ANodeOffFallsToTheLink) {
  const FileSendPlan plan = Plan({NewApp(DeliveryMode::All)});
  EXPECT_TRUE(plan.version2);
  EXPECT_TRUE(plan.https) << "a reader not on first delivery: the node and HTTPS";
  const ContentRef sent = Send(plan);
  EXPECT_EQ(sent.holders, std::vector<RelayId>{TheNode()});
  EXPECT_FALSE(sent.url.empty());

  node_->SetOffline(true);
  auto got = Fetch(sent);
  ASSERT_TRUE(got) << got.error().message;
  EXPECT_EQ(*got, sealed_);
  EXPECT_EQ(downloads_, 1);
}

TEST_F(FileDeliveryLab, ANodeOffWithTheNodeAloneIsAskedForAndOffered) {
  const ContentRef sent = Send(Plan({NewApp()}));
  ASSERT_TRUE(sent.url.empty());
  node_->SetOffline(true);
  FileOfferBook book;
  EXPECT_FALSE(Fetch(sent, &book)) << "the node alone, off: the ladder ends";

  // The person asks; the sending phone answers. The node is still off: the file goes to its HTTPS relay.
  ASSERT_TRUE(book.MayAsk(AskedFileOf(sent), kNow));
  book.NoteAsked(AskedFileOf(sent), AskedMessage{.thread_id = "t1", .message_id = "m1"}, kNow);
  std::vector<FileOffer> offers;
  FileAskAnswerer phone(Answerer([](const std::string& device) { return device == "12D3KooWphone"; }, sent, offers));
  phone.Answer(AskFor(sent, "12D3KooWphone"), kReader);
  ASSERT_EQ(offers.size(), 1u);
  EXPECT_EQ(offers[0].result, FileOfferResult::Url);
  ASSERT_TRUE(book.Take(offers[0], kNow)) << "the asking device fetches again";

  auto got = Fetch(sent, &book);
  ASSERT_TRUE(got) << got.error().message;
  EXPECT_EQ(*got, sealed_) << "sealed again to the same bytes: the reference holds";
}

TEST_F(FileDeliveryLab, AReplacedPhonesAskIsAnsweredByTheMainDevice) {
  const ContentRef sent = Send(Plan({NewApp()}));
  // The phone that sent it is replaced, and its hold is gone with it (released, or ended).
  ReleaseNodeHolds(StoreAs(kSender), sent);
  ASSERT_FALSE(node_->HasWhole(sent.blob_id));
  FileOfferBook book;
  EXPECT_FALSE(Fetch(sent, &book));

  // The account's list now: the main device and the new phone. The old phone is not on it: the main one answers.
  const std::vector<std::string> listed = {"12D3KooWmain", "12D3KooWnewphone"};
  const auto speaks_for = [&listed](const std::string& self) {
    return [&listed, self](const std::string& device) {
      if (device == self) {
        return true;
      }
      return std::find(listed.begin(), listed.end(), device) == listed.end() && self == listed.front();
    };
  };
  std::vector<FileOffer> offers;
  FileAskAnswerer new_phone(Answerer(speaks_for("12D3KooWnewphone"), sent, offers));
  new_phone.Answer(AskFor(sent, "12D3KooWoldphone"), kReader);
  EXPECT_TRUE(offers.empty()) << "not the main device";
  FileAskAnswerer main_device(Answerer(speaks_for("12D3KooWmain"), sent, offers));
  main_device.Answer(AskFor(sent, "12D3KooWoldphone"), kReader);
  ASSERT_EQ(offers.size(), 1u);
  EXPECT_EQ(offers[0].result, FileOfferResult::Node) << "the node the reader reaches, held again";
  EXPECT_TRUE(node_->Holds(kSender, sent.blob_id));

  (void)book.Take(offers[0], kNow);
  auto got = Fetch(sent, &book);
  ASSERT_TRUE(got) << got.error().message;
  EXPECT_EQ(*got, sealed_);
  EXPECT_EQ(uploads_, 0);
}

} // namespace
} // namespace pp::messaging
