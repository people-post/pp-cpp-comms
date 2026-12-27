// A chat's files around the profile's closing, on a whole hub with a files relay on this machine: after the profile
// opens again on the same hub (a reset) files go and come as before. The hub closes as the app closes it: asked to
// stop, the runtime quiesced, then Shutdown, then the profile.
#include "messaging/hub/ConversationsHub.h"
#include "messaging/hub/ProfileData.h"
#include "messaging/hub/SessionRuntimes.h"
#include "messaging/hub/tests/InMemoryProfileStorage.h"

#include "common/Utilities.h"
#include "common/ValueJson.h"
#include "common/runtime/AppRuntime.h"
#include "core/base/testing/TeardownLikeTheApp.h"
#include "core/crypto/ProfileSecretsEngine.h"
#include "core/directory/DirectoryCodecs.h"
#include "core/net/testing/TestRelayCertificates.h"
#include "core/sockets/testing/ScriptedHttpServer.h"
#include "delivery/ChatPayloadCodec.h"
#include "delivery/types/MessagingLimits.h"
#include "messaging/attachments/AttachmentContent.h"
#include "messaging/attachments/AttachmentFetchWorkflow.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include "messaging/testing/TestAccount.h"
#include "messaging/types/Names.h"

namespace pp::messaging {
namespace {

constexpr size_t kSmall = 200'000;
constexpr size_t kLarge = kMaxDirectAttachmentBytes + 1; // on the upload lane

/** Our relay on this machine, its files with it: each step of an upload and a download, and a hook before its answer. */
class FilesRelay {
public:
  FilesRelay() {
    certificate_ = relay_.Certificate(1, {server_.Origin()}, 12);
    server_.SetHandler([this](const core::test::ScriptedHttpServer::Request& request) { return Answer(request); });
  }
  ~FilesRelay() { server_.Stop(); }
  FilesRelay(const FilesRelay&) = delete;
  FilesRelay& operator=(const FilesRelay&) = delete;

  std::string Origin() const { return server_.Origin(); }
  std::string IdText() const { return relay_.IdText(); }
  const std::string& Certificate() const { return certificate_; }
  void SetAccount(std::string account_id) {
    std::lock_guard lock(mu_);
    account_id_ = std::move(account_id);
  }
  /** How often a step was asked: start, put, complete, download. */
  int Count(const std::string& step) {
    std::lock_guard lock(mu_);
    return counts_[step];
  }

private:
  core::test::ScriptedHttpServer::Reply Answer(const core::test::ScriptedHttpServer::Request& request) {
    const std::string path = request.target.substr(0, request.target.find('?'));
    std::string step;
    core::test::ScriptedHttpServer::Reply reply;
    Object answer;
    answer.set("success", true);
    if (path == "/v1/register/start") {
      answer.set("challenge", std::string("c"));
    } else if (path == "/v1/register/finish") {
      std::lock_guard lock(mu_);
      answer.set("account_id", account_id_);
      answer.set("registration_id", std::string("r"));
      answer.set("expires_at", std::string("2099-01-01T00:00:00.000Z"));
      answer.set("account_card_status", std::string("stored"));
      answer.set("kem_bound", true);
    } else if (path == "/v1/blob/start") {
      step = "start";
      answer.set("blob_id", std::string("11111111-2222-3333-4444-555555555555"));
      answer.set("mode", std::string("single"));
      answer.set("upload_url", server_.Origin() + "/put");
    } else if (path == "/put") {
      step = "put";
      std::lock_guard lock(mu_);
      stored_ = request.body;
    } else if (path == "/v1/blob/complete") {
      step = "complete";
      answer.set("share_path", std::string("/v1/blob/11111111-2222-3333-4444-555555555555/download?t=token"));
    } else if (path == "/v1/blob/list") {
      answer.set("files", ArrayValue({}));
    } else if (path.ends_with("/download")) {
      step = "download";
    } else if (path != "/v1/blob/delete") {
      return {.status = 404, .headers = {}, .body = "{}"};
    }
    reply.body = DumpJson(answer);
    if (!step.empty()) {
      std::lock_guard lock(mu_);
      ++counts_[step];
      if (step == "download") {
        reply.body = stored_;
      }
    }
    return reply;
  }

  core::test::TestRelay relay_{11};
  std::string certificate_;
  std::mutex mu_;
  std::string account_id_;
  std::string stored_;
  std::map<std::string, int> counts_;
  core::test::ScriptedHttpServer server_;
};

/** Set once, by any thread; the test waits for it. */
class Flag {
public:
  void Set() {
    std::lock_guard lock(mu_);
    set_ = true;
    changed_.notify_all();
  }
  bool Wait() {
    std::unique_lock lock(mu_);
    return changed_.wait_for(lock, std::chrono::seconds(60), [this]() { return set_; });
  }

private:
  std::mutex mu_;
  std::condition_variable changed_;
  bool set_ = false;
};

class ChatFilesTeardownTest : public ::testing::Test {
protected:
  ChatFilesTeardownTest()
      : data_dir_(std::filesystem::temp_directory_path() / ("pp_chat_files_" + util::GenerateUuid())) {}
  ~ChatFilesTeardownTest() override {
    Close();
    hub_.Free();
    AppRuntime::Shutdown();
    std::error_code ec;
    std::filesystem::remove_all(data_dir_, ec);
  }

  /** The profile opens, registered at our relay, in a chat with Bo. */
  void Open() {
    AppRuntime::Initialize(AppRuntimeConfig{});
    AppRuntime::ReopenAfterTeardown();
    std::filesystem::create_directories(data_dir_);
    if (!secrets_.IsInitialized()) {
      ASSERT_TRUE(secrets_.Initialize(data_dir_.string()));
      hub_->BindSecrets(secrets_);
    }
    auto opened = ProfileData::Open(
        {.open_stores = &test::OpenInMemoryProfileStores, .open_content_index = &test::OpenInMemoryObjectIndex},
        data_dir_.string(), "");
    ASSERT_TRUE(opened) << opened.error().message;
    profile_ = std::move(*opened);
    runtimes_.OpenProfile(*profile_);
    HubSettings settings;
    settings.relay = {.base_url = relay_.Origin(), .relay_id = relay_.IdText()};
    settings.registration = settings.relay;
    settings.org_relay_certificate_b64 = relay_.Certificate();
    settings.developer_relays = true;
    auto initialized = hub_->Initialize(settings, *profile_);
    ASSERT_TRUE(initialized) << initialized.error().message;
    ASSERT_TRUE(secrets_.Unlock(SecretText("1234")));
    auto ready = hub_->EnsureMessagingReady();
    ASSERT_TRUE(ready) << ready.error().message;
    relay_.SetAccount(profile_->identity->Get().value().account_id);
    auto registered = runtimes_.registrations.FinishAndPersistRegistration("Nick");
    ASSERT_TRUE(registered) << registered.error().message;
    hub_->Attachments().SetAllowLocalCdnForTest(true);
    ASSERT_TRUE(profile_->peer_cards->AddAccountCard(bo_.DeviceCard(), util::NowUnixMs(), "directory"));
    DirectChatTarget target;
    target.peer_identity_kind = ContactIdKindToString(core::ContactIdKind::Account);
    target.peer_identity_value = bo_.account_id;
    target.channel = ThreadChannel::E2ePublic;
    auto thread = profile_->threads->FindOrCreateDirectThread(target, "", "Bo");
    ASSERT_TRUE(thread) << thread.error().message;
    thread_id_ = thread->id;
  }
  /** As the app closes a profile. False: work was still running at the budget. */
  bool Close() {
    if (!profile_) {
      return true;
    }
    hub_->RequestShutdown();
    const bool quiet = AppRuntime::QuiesceForTeardown(std::chrono::seconds(30));
    hub_->Shutdown();
    runtimes_.CloseProfile();
    profile_.reset();
    return quiet;
  }

  struct Sent {
    Flag done;
    std::optional<Roe<ThreadMessage>> answer;
  };
  std::shared_ptr<Sent> Send(const size_t bytes) {
    auto sent = std::make_shared<Sent>();
    hub_->SendAttachmentAsync(
        thread_id_,
        OutgoingAttachment{.filename = "notes.txt", .mime = "text/plain", .bytes = std::vector<uint8_t>(bytes, 0x42)},
        [sent](Roe<ThreadMessage> answer) {
          sent->answer.emplace(std::move(answer));
          sent->done.Set();
        });
    return sent;
  }

  /** The file of `message` leaves this device and is downloaded from the relay. */
  void DropAndFetchAgain(const ThreadMessage& message) {
    auto fields = ChatPayloadCodec::DecodeAttachmentJson(message.payload_json);
    ASSERT_TRUE(fields) << fields.error().message;
    const std::shared_ptr<CasStore> content = hub_->Content();
    ASSERT_GT(AttachmentLocalBytes(*content, fields->content_hash), 0u) << "our sent copy";
    Flag deleted;
    hub_->DeleteLocalAttachments({{thread_id_, fields->content_hash}},
                                 [&deleted](StoredAttachmentDeleteResult) { deleted.Set(); });
    ASSERT_TRUE(deleted.Wait());
    ASSERT_EQ(AttachmentLocalBytes(*content, fields->content_hash), 0u);
    hub_->RequestAttachmentDownload(thread_id_, message.id);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (AttachmentLocalBytes(*content, fields->content_hash) == 0) {
      ASSERT_LT(std::chrono::steady_clock::now(), deadline) << "never downloaded";
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
  }

  const core::test::TestAccount bo_ = core::test::TestAccount::Make();
  FilesRelay relay_;
  std::filesystem::path data_dir_;
  ProfileSecretsEngine secrets_;
  std::unique_ptr<ProfileData> profile_;
  SessionRuntimes runtimes_;
  test::TestOwner<ConversationsHub> hub_{runtimes_};
  std::string thread_id_;
};

TEST_F(ChatFilesTeardownTest, FilesGoAgainAfterTheProfileOpensAgainOnTheSameHub) {
  for (const char* run : {"the first profile", "the same hub, opened again"}) {
    ASSERT_NO_FATAL_FAILURE(Open()) << run;
    for (const size_t bytes : {kSmall, kLarge}) {
      const int puts = relay_.Count("complete");
      const auto sent = Send(bytes);
      ASSERT_TRUE(sent->done.Wait()) << run << ", " << bytes << " bytes: never answered";
      EXPECT_TRUE(*sent->answer) << run << ", " << bytes << " bytes: " << sent->answer->error().message;
      EXPECT_EQ(relay_.Count("complete"), puts + 1) << run << ", " << bytes << " bytes";
      ASSERT_TRUE(*sent->answer);
      ASSERT_NO_FATAL_FAILURE(DropAndFetchAgain(**sent->answer)) << run << ", " << bytes << " bytes";
    }
    EXPECT_TRUE(Close());
  }
}

} // namespace
} // namespace pp::messaging
