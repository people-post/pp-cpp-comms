// A chat's files around the profile's closing, on a whole hub with a files relay on this machine. A send, a resumed send
// and a download are each stopped at every step of theirs: the hub closes without waiting longer than the step under
// way, nothing reaches what went (run under ASan and TSan), and a send that did not go is there to be sent again. What
// waits (for its sender's pace, behind another large file) never starts once the profile closes. After the profile
// opens again on the same hub (a reset) files go and come as before. With no profile open every function says so, and a
// callback set then is heard once one opens. The hub closes as the app closes it: asked to stop, the runtime quiesced,
// then Shutdown, then the profile.
#include "messaging/hub/ConversationsHub.h"
#include "messaging/hub/ProfileData.h"
#include "messaging/hub/SessionRuntimes.h"
#include "messaging/hub/tests/InMemoryProfileStorage.h"

#include "common/Utilities.h"
#include "common/ValueJson.h"
#include "common/runtime/AppRuntime.h"
#include "core/base/PathUtf8.h"
#include "core/base/testing/TeardownLikeTheApp.h"
#include "core/crypto/ProfileSecretsEngine.h"
#include "core/directory/DirectoryCodecs.h"
#include "core/net/testing/TestRelayCertificates.h"
#include "core/sockets/TcpSockets.h"
#include "core/sockets/testing/ScriptedHttpServer.h"
#include "delivery/ChatPayloadCodec.h"
#include "delivery/hub/OwnerKey.h"
#include "delivery/types/MessagingLimits.h"
#include "messaging/AttachmentCache.h"
#include "messaging/attachments/AttachmentContent.h"
#include "messaging/attachments/AttachmentFetchWorkflow.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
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
  /**
   * Called with each step's name (start, put, complete, download, delete) before its answer, on the server's thread.
   * Comes back once the one before runs no more: what that one used may go then. Not from a step.
   */
  void SetOnStep(std::function<void(const std::string& step)> on_step) {
    std::unique_lock lock(mu_);
    on_step_.swap(on_step);
    step_over_.wait(lock, [this]() { return !in_step_; });
  }
  /** `percent` of our space on the relay is in use. */
  void SetSpaceUsed(const uint64_t percent) {
    std::lock_guard lock(mu_);
    space_used_percent_ = percent;
  }
  /** How often a step was asked. */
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
      answer.set("share_path", std::string("/api/relay/v1/blob/11111111-2222-3333-4444-555555555555/download?t=token"));
    } else if (path == "/v1/blob/list") {
      answer.set("files", ArrayValue({}));
      std::lock_guard lock(mu_);
      Object usage;
      usage.setJsonUInt("bytes_used", space_used_percent_);
      usage.setJsonUInt("quota_bytes", 100);
      answer.set("usage", usage);
    } else if (path.ends_with("/download")) {
      step = "download";
    } else if (path == "/v1/blob/delete") {
      step = "delete";
    } else {
      return {.status = 404, .headers = {}, .body = "{}"};
    }
    reply.body = DumpJson(answer);
    std::function<void(const std::string&)> on_step;
    if (!step.empty()) {
      std::lock_guard lock(mu_);
      ++counts_[step];
      on_step = on_step_;
      in_step_ = on_step != nullptr;
      if (step == "download") {
        reply.body = stored_;
      }
    }
    if (on_step) {
      on_step(step);
      on_step = nullptr;
      std::lock_guard lock(mu_);
      in_step_ = false;
      step_over_.notify_all();
    }
    return reply;
  }

  core::test::TestRelay relay_{11};
  std::string certificate_;
  std::mutex mu_;
  std::string account_id_;
  std::string stored_;
  std::map<std::string, int> counts_;
  uint64_t space_used_percent_ = 0;
  std::function<void(const std::string&)> on_step_;
  /** A step's callback runs (the server answers one request at a time). */
  bool in_step_ = false;
  std::condition_variable step_over_;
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
  bool Wait(const std::chrono::milliseconds at_most = std::chrono::seconds(60)) {
    std::unique_lock lock(mu_);
    return changed_.wait_for(lock, at_most, [this]() { return set_; });
  }

private:
  std::mutex mu_;
  std::condition_variable changed_;
  bool set_ = false;
};

/** Holds the relay in a step, before its answer, until `go_on` is set; lets go of the relay when the test is done. */
class HeldStep {
public:
  HeldStep(FilesRelay& relay, const std::string& held) : relay_(relay) {
    relay_.SetOnStep([this, held](const std::string& step) {
      if (step == held) {
        reached.Set();
        go_on.Wait();
      }
    });
  }
  ~HeldStep() {
    go_on.Set();
    relay_.SetOnStep(nullptr);
  }
  HeldStep(const HeldStep&) = delete;
  HeldStep& operator=(const HeldStep&) = delete;

  Flag reached;
  Flag go_on;

private:
  FilesRelay& relay_;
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
  void Open(const HubPolicyPrefs& policy = {}) {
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
    settings.policy = policy;
    auto initialized = hub_->Initialize(settings, *profile_);
    ASSERT_TRUE(initialized) << initialized.error().message;
    ASSERT_TRUE(secrets_.Unlock(SecretText("1234")));
    auto ready = hub_->EnsureMessagingReady();
    ASSERT_TRUE(ready) << ready.error().message;
    relay_.SetAccount(profile_->identity->Get().value().account_id);
    auto registered = runtimes_.registrations.FinishAndPersistRegistration("Nick");
    ASSERT_TRUE(registered) << registered.error().message;
    hub_->Files().Downloads(kOwner).SetAllowLocalCdnForTest(true);
    ASSERT_TRUE(profile_->peer_cards->AddAccountCard(bo_.DeviceCard(), util::NowUnixMs(), "directory"));
    DirectChatTarget target;
    target.peer_identity_kind = ContactIdKindToString(core::ContactIdKind::Account);
    target.peer_identity_value = bo_.account_id;
    target.channel = ThreadChannel::E2ePublic;
    auto thread = profile_->threads->FindOrCreateDirectThread(target, "", "Bo");
    ASSERT_TRUE(thread) << thread.error().message;
    thread_id_ = thread->id;
  }
  /**
   * As the app closes a profile. False: work was still running at the budget. `asked` runs once the hub was asked to
   * stop, `quiet_now` once no worker runs any more, right before the hub's Shutdown.
   */
  bool Close(const std::function<void()>& asked = {}, const std::function<void()>& quiet_now = {}) {
    if (!profile_) {
      return true;
    }
    hub_->RequestShutdown();
    if (asked) {
      asked();
    }
    const bool quiet = AppRuntime::QuiesceForTeardown(std::chrono::seconds(30));
    if (quiet_now) {
      quiet_now();
    }
    hub_->Shutdown();
    runtimes_.CloseProfile();
    profile_.reset();
    return quiet;
  }

  /**
   * The same while a transfer is held at the relay: `go_on` lets it go once the hub's Shutdown told the transfers to
   * stop. One that waits for the relay's answer ends only then; one our side can break off ends at once.
   */
  void CloseUnderATransfer(Flag& go_on) {
    std::atomic<bool> told{false};
    std::thread relay;
    EXPECT_TRUE(Close({}, [&]() {
      relay = std::thread([&]() {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!hub_->Files().TransfersStopping(kOwner) && std::chrono::steady_clock::now() < deadline) {
          std::this_thread::yield();
        }
        told = hub_->Files().TransfersStopping(kOwner);
        go_on.Set();
      });
    }));
    relay.join(); // a transfer told to stop may end, and Shutdown come back, before that thread has looked
    EXPECT_TRUE(told) << "Shutdown never told the transfer to stop";
  }

  struct Sent {
    Flag done;
    std::optional<Roe<ThreadMessage>> answer;
  };
  std::shared_ptr<Sent> Send(const size_t bytes) {
    auto sent = std::make_shared<Sent>();
    hub_->Files().SendAttachmentAsync(
        thread_id_,
        OutgoingAttachment{.filename = "notes.txt", .mime = "text/plain", .bytes = std::vector<uint8_t>(bytes, 0x42)},
        [sent](Roe<ThreadMessage> answer) {
          sent->answer.emplace(std::move(answer));
          sent->done.Set();
        });
    return sent;
  }

  std::shared_ptr<Sent> Resume(const std::string& record_id) {
    auto sent = std::make_shared<Sent>();
    hub_->Files().ResumeAttachmentAsync(thread_id_, record_id, [sent](Roe<ThreadMessage> answer) {
      sent->answer.emplace(std::move(answer));
      sent->done.Set();
    });
    return sent;
  }
  /** A file of ours sent into the chat; its message. */
  ThreadMessage OurFileMessage(const size_t bytes) {
    const auto sent = Send(bytes);
    EXPECT_TRUE(sent->done.Wait());
    EXPECT_TRUE(*sent->answer) << sent->answer->error().message;
    return **sent->answer;
  }
  /** A message of Bo's with a file (`fields`) comes into the chat. */
  void FromBo(const std::string& id, const ContentRef& fields) {
    ThreadMessage from_bo;
    from_bo.id = id;
    from_bo.thread_id = thread_id_;
    from_bo.sender_contact_id = bo_.account_id;
    from_bo.content_type = ChatContentType::Attachment;
    from_bo.payload_json = ChatPayloadCodec::AttachmentFieldsToJson(fields);
    hub_->Files().Downloads(kOwner).EnqueueFromMessage(thread_id_, from_bo);
  }
  /** The fields of a file like one we sent, but another: `bytes` long, as its message says. */
  ContentRef AnotherFile(const uint64_t bytes) {
    if (!sent_fields_) {
      sent_fields_ = ChatPayloadCodec::DecodeAttachmentJson(OurFileMessage(kSmall).payload_json).value();
    }
    sent_fields_->content_hash.front() = static_cast<uint8_t>(sent_fields_->content_hash.front() + 1);
    sent_fields_->byte_length = bytes;
    return *sent_fields_;
  }
  /** The relay is asked for `count` downloads in all, and for no more once the workers are done. */
  void ExpectDownloads(const int count, const char* why) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (relay_.Count("download") < count) {
      ASSERT_LT(std::chrono::steady_clock::now(), deadline) << why;
      ASSERT_TRUE(AppRuntime::DrainWorkersThenUI());
    }
    ASSERT_TRUE(AppRuntime::DrainWorkersThenUI());
    EXPECT_EQ(relay_.Count("download"), count) << why;
  }
  static std::vector<uint8_t> HashOf(const ThreadMessage& message) {
    return ChatPayloadCodec::DecodeAttachmentJson(message.payload_json).value().content_hash;
  }
  /** The file of `message` leaves this device. */
  void Drop(const ThreadMessage& message) {
    const std::shared_ptr<CasStore> content = hub_->Content();
    ASSERT_GT(AttachmentLocalBytes(*content, HashOf(message)), 0u) << "our sent copy";
    Flag deleted;
    hub_->Files().DeleteLocalAttachments({{thread_id_, HashOf(message)}},
                                         [&deleted](StoredAttachmentDeleteResult) { deleted.Set(); });
    ASSERT_TRUE(deleted.Wait());
    ASSERT_EQ(AttachmentLocalBytes(*content, HashOf(message)), 0u);
  }
  /** The file of `message` leaves this device and is downloaded from the relay. */
  void DropAndFetchAgain(const ThreadMessage& message) {
    ASSERT_NO_FATAL_FAILURE(Drop(message));
    const std::shared_ptr<CasStore> content = hub_->Content();
    hub_->Files().RequestAttachmentDownload(thread_id_, message.id);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (AttachmentLocalBytes(*content, HashOf(message)) == 0) {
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
  std::optional<ContentRef> sent_fields_;
};

// The relay's hook is taken away only once it runs no more, so what it uses may go then.
TEST(FilesRelayTest, AStepIsOverBeforeItsHookIsTakenAway) {
  FilesRelay relay;
  Flag reached;
  Flag go_on;
  std::atomic<bool> over{false};
  relay.SetOnStep([&](const std::string&) {
    reached.Set();
    go_on.Wait();
    over = true;
  });
  const std::string origin = relay.Origin();
  const auto port = static_cast<uint16_t>(std::stoi(origin.substr(origin.rfind(':') + 1)));
  auto asks = core::sockets::ConnectLoopback(port);
  ASSERT_TRUE(asks) << asks.error().message;
  const core::sockets::OwnedSocket socket(*asks);
  ASSERT_TRUE(core::sockets::SendAll(socket.Get(), "GET /download HTTP/1.1\r\nHost: relay\r\n\r\n"));
  ASSERT_TRUE(reached.Wait());
  Flag taken_away;
  std::thread takes([&]() {
    relay.SetOnStep(nullptr);
    EXPECT_TRUE(over) << "the step still ran";
    taken_away.Set();
  });
  EXPECT_FALSE(taken_away.Wait(std::chrono::milliseconds(50)));
  go_on.Set();
  takes.join();
}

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

enum class What { Send, Resume, Download };

struct Stop {
  What what;
  size_t bytes;
  const char* step;
  /** The step under way ends only once the hub's Shutdown stopped the transfers (their threads: no quiesce waits). */
  bool late;
};

std::string NameOf(const ::testing::TestParamInfo<Stop>& info) {
  const Stop& stop = info.param;
  return std::string(stop.what == What::Send ? "Send" : (stop.what == What::Resume ? "Resume" : "Download")) +
         (stop.bytes == kLarge ? "Large" : "Small") + "At_" + stop.step + (stop.late ? "_Late" : "");
}

class ChatFilesStoppedTest : public ChatFilesTeardownTest, public ::testing::WithParamInterface<Stop> {};

TEST_P(ChatFilesStoppedTest, TheProfileClosesAndNothingIsLost) {
  const Stop& stop = GetParam();
  ASSERT_NO_FATAL_FAILURE(Open());
  // Before the stop: a resumed send has a record whose first try failed, a download a file that is not here.
  std::string record_id;
  std::optional<ThreadMessage> message;
  if (stop.what == What::Resume) {
    auto first = std::make_shared<Sent>();
    hub_->Files().SendAttachmentAsync(
        thread_id_,
        OutgoingAttachment{
            .filename = "notes.txt", .mime = "text/plain", .bytes = std::vector<uint8_t>(stop.bytes, 0x42)},
        [first](Roe<ThreadMessage> answer) {
          first->answer.emplace(std::move(answer));
          first->done.Set();
        },
        [](uint64_t, uint64_t) { return false; }); // its upload fails: kept for a retry
    ASSERT_TRUE(first->done.Wait());
    ASSERT_FALSE(*first->answer);
    const auto pending = hub_->Files().PendingOutgoingAttachments(thread_id_);
    ASSERT_EQ(pending.size(), 1u);
    record_id = pending[0].id;
  } else if (stop.what == What::Download) {
    const auto sent = Send(stop.bytes);
    ASSERT_TRUE(sent->done.Wait());
    ASSERT_TRUE(*sent->answer) << sent->answer->error().message;
    message = **sent->answer;
    ASSERT_NO_FATAL_FAILURE(Drop(*message));
  }

  HeldStep held(relay_, stop.step);
  std::shared_ptr<Sent> sent;
  if (stop.what == What::Download) {
    hub_->Files().RequestAttachmentDownload(thread_id_, message->id);
  } else {
    sent = stop.what == What::Send ? Send(stop.bytes) : Resume(record_id);
  }
  ASSERT_TRUE(held.reached.Wait()) << "the relay was never asked to " << stop.step;
  if (stop.late) {
    const int puts = relay_.Count("put");
    CloseUnderATransfer(held.go_on);
    if (std::string(stop.step) == "start") {
      EXPECT_EQ(relay_.Count("put"), puts) << "told to stop, it did not go on";
    }
  } else {
    EXPECT_TRUE(Close([&held]() { held.go_on.Set(); })) << "a worker still ran";
  }

  const std::string chat = thread_id_;
  ASSERT_NO_FATAL_FAILURE(Open()) << "the hub opens again";
  if (sent) {
    const bool went = sent->answer && *sent->answer;
    EXPECT_EQ(hub_->Files().PendingOutgoingAttachments(chat).size(), went ? 0u : 1u)
        << (went ? "it went" : "what did not go is there to be sent again");
  }
  const auto again = Send(kSmall);
  ASSERT_TRUE(again->done.Wait());
  EXPECT_TRUE(*again->answer) << again->answer->error().message;
}

INSTANTIATE_TEST_SUITE_P(EachStep, ChatFilesStoppedTest, ::testing::ValuesIn([]() {
                           std::vector<Stop> stops;
                           for (const What what : {What::Send, What::Resume}) {
                             for (const char* step : {"start", "put", "complete"}) {
                               stops.push_back({what, kSmall, step, false});
                               stops.push_back({what, kLarge, step, false});
                               stops.push_back({what, kLarge, step, true});
                             }
                           }
                           stops.push_back({What::Download, kSmall, "download", false});
                           stops.push_back({What::Download, kLarge, "download", false});
                           stops.push_back({What::Download, kLarge, "download", true});
                           return stops;
                         }()),
                         NameOf);

// A download that waits for its sender's pace holds a wake for later; one behind another large file waits on the lane.
// Neither starts once the profile closes, whenever the wake comes.
TEST_F(ChatFilesTeardownTest, WhatWaitsNeverStartsOnceTheProfileCloses) {
  ASSERT_NO_FATAL_FAILURE(Open());
  std::vector<std::function<void()>> wakes;
  std::mutex wakes_mu;
  AttachmentFetchWorkflow& downloads = hub_->Files().Downloads(kOwner);
  downloads.SetBudgetWakeForTest([&](int64_t, std::function<void()> wake) {
    std::lock_guard lock(wakes_mu);
    wakes.push_back(std::move(wake));
  });
  AttachmentLimits limits;
  limits.auto_download_max_count_per_minute = 1;
  downloads.SetLimits(limits);
  for (int i = 0; i < 3; ++i) { // three files Bo sent, one a minute allowed
    FromBo("from-bo-" + std::to_string(i), AnotherFile(kSmall));
  }
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
  while (downloads.AwaitingBudgetForTest("") < 2) {
    ASSERT_LT(std::chrono::steady_clock::now(), deadline);
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  ASSERT_TRUE(Close());
  const int asked = relay_.Count("download");
  const auto run_wakes = [&]() {
    std::vector<std::function<void()>> due;
    {
      std::lock_guard lock(wakes_mu);
      due = wakes;
    }
    for (const auto& wake : due) {
      wake();
    }
  };
  ASSERT_FALSE(wakes.empty()) << "a wake was set for what waited";
  run_wakes(); // the profile is closed
  AppRuntime::ReopenAfterTeardown();
  run_wakes(); // and with the runtime at work again
  ASSERT_TRUE(AppRuntime::DrainWorkersThenUI());
  EXPECT_EQ(relay_.Count("download"), asked);
}

TEST_F(ChatFilesTeardownTest, ALargeFileBehindAnotherIsNeverAskedForOnceTheProfileCloses) {
  ASSERT_NO_FATAL_FAILURE(Open());
  const ThreadMessage first = OurFileMessage(kLarge);
  const ThreadMessage second = OurFileMessage(kLarge + 1);
  ASSERT_NO_FATAL_FAILURE(Drop(first));
  ASSERT_NO_FATAL_FAILURE(Drop(second));
  HeldStep held(relay_, "download");
  hub_->Files().RequestAttachmentDownload(thread_id_, first.id);
  ASSERT_TRUE(held.reached.Wait());
  hub_->Files().RequestAttachmentDownload(thread_id_, second.id);
  CloseUnderATransfer(held.go_on);
  EXPECT_EQ(relay_.Count("download"), 1);
}

// With no profile open, before the first and after one closed: what a page asks is refused, empty, or does nothing.
TEST_F(ChatFilesTeardownTest, WithNoProfileOpenEveryFunctionSaysSo) {
  const auto closed = [this](const char* when) {
    const auto refused = [when](const std::shared_ptr<Sent>& sent, const char* what) {
      ASSERT_TRUE(sent->done.Wait()) << what << " " << when;
      ASSERT_FALSE(*sent->answer) << what << " " << when;
      EXPECT_EQ(sent->answer->error().message, "Messaging hub not initialized") << what << " " << when;
    };
    refused(Send(kSmall), "send");
    refused(Send(kLarge), "send large");
    refused(Resume("record"), "resume");
    EXPECT_EQ(hub_->Files().AskForFile("t", "m").error().message, "Messaging is not ready") << when;
    EXPECT_EQ(hub_->Files().OurRelayFiles({}, Error("x")).error().message, "Messaging hub not initialized") << when;
    EXPECT_EQ(hub_->Files().PlanRelayQuotaRecovery(Error("x")).error().message, "Messaging hub not initialized")
        << when;
    EXPECT_EQ(hub_->Files().DeleteRelayFileById("b").error().message, "Messaging hub not initialized") << when;
    EXPECT_TRUE(hub_->Files().PendingOutgoingAttachments("t").empty()) << when;
    EXPECT_FALSE(hub_->Files().PendingOutgoingAttachmentsChecked("t").has_value()) << when;
    EXPECT_FALSE(hub_->Files().FileAskRefusal("t", "m").has_value()) << when;
    EXPECT_TRUE(hub_->Files().ListStoredAttachments().empty()) << when;
    EXPECT_EQ(hub_->Files().ReleasableAttachmentBytes({{"t", {1}}}), 0u) << when;
    EXPECT_EQ(hub_->Files().GridThumbnailPath("t", {1}), "") << when;
    EXPECT_EQ(hub_->Files().AttachmentProgressForKey("k"), -1) << when;
    bool answered = false;
    hub_->Files().DeleteLocalAttachments({{"t", {1}}}, [&answered](StoredAttachmentDeleteResult) { answered = true; });
    EXPECT_TRUE(answered) << when;
    hub_->Files().RequestAttachmentDownload("t", "m");
    hub_->Files().CancelAttachmentDownload("t", "m");
    hub_->Files().RequestGridThumbnail("t", {1}, "image/png", 1);
    hub_->Files().CancelGridThumbnails(1);
    hub_->Files().CancelChatPreviews();
    hub_->Files().EnsureThreadAttachments("t");
    hub_->Files().RetryAttachmentDownload("t", "m");
    EXPECT_FALSE(hub_->Files().AttachmentInfoForMessage("t", "m").has_value()) << when;
    EXPECT_FALSE(hub_->Files().AttachmentLocalPathForMessage("t", "m").has_value()) << when;
    EXPECT_FALSE(hub_->Files().AttachmentOpenPathForMessage("t", "m").has_value()) << when;
    EXPECT_TRUE(hub_->Files().AttachmentOpenNeedsConfirmForMessage("t", "m")) << when << ": not known, so asked";
    EXPECT_EQ(hub_->Files().AttachmentStoredBytes({1}), 0u) << when;
    EXPECT_FALSE(hub_->Files().StoredAttachmentPlaintext({1})) << when;
    EXPECT_FALSE(hub_->Files().StoreAiImage("t", {1}, "image/png")) << when;
    EXPECT_FALSE(hub_->Files().AiImageViewPath("t", {1}, "image/png").has_value()) << when;
  };
  AppRuntime::Initialize(AppRuntimeConfig{});
  closed("before the first");
  ASSERT_NO_FATAL_FAILURE(Open());
  EXPECT_TRUE(Close());
  AppRuntime::ReopenAfterTeardown();
  closed("after one closed");
}

TEST_F(ChatFilesTeardownTest, ACallbackSetWithNoProfileOpenIsHeardOnceOneOpensAndAfterItOpensAgain) {
  std::atomic<int> warned{0};
  std::atomic<int> stored{0};
  hub_->Files().SetOnBlobSpaceWarning([&warned](const int percent) { warned = percent; });
  hub_->Files().SetOnStoredAttachmentsChanged([&stored]() { ++stored; });
  relay_.SetSpaceUsed(85);
  for (const char* run : {"the first profile", "opened again"}) {
    ASSERT_NO_FATAL_FAILURE(Open()) << run;
    stored = 0;
    const ThreadMessage message = OurFileMessage(kSmall);
    ASSERT_NO_FATAL_FAILURE(DropAndFetchAgain(message)) << run;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (stored == 0 || warned == 0) {
      AppRuntime::DrainWorkersThenUI();
      ASSERT_LT(std::chrono::steady_clock::now(), deadline) << run << " stored=" << stored << " warned=" << warned;
    }
    EXPECT_EQ(warned, 85) << "once per level and run of the app";
    EXPECT_TRUE(Close());
    stored = 0;
    AppRuntime::ReopenAfterTeardown();
    ASSERT_TRUE(AppRuntime::DrainWorkersThenUI());
    EXPECT_EQ(stored, 0) << "nothing is heard of a closed profile";
  }
}

TEST_F(ChatFilesTeardownTest, AClosedProfileIsHeardOfNoMoreAndItsContentIsLetGoOf) {
  std::atomic<int> moved{0};
  hub_->Files().SetOnAttachmentProgress([&moved](const std::map<std::string, int>&) { ++moved; });
  ASSERT_NO_FATAL_FAILURE(Open());
  std::atomic<int64_t> now{1};
  hub_->Files().Downloads(kOwner).SetClockForTest(
      [&now]() { return now += 60'000; }); // no report held back as too soon
  hub_->Files().Downloads(kOwner).SetProgress("a download", 10);
  ASSERT_TRUE(AppRuntime::DrainWorkersThenUI());
  EXPECT_EQ(moved, 1) << "while it is open";
  const std::weak_ptr<CasStore> content = hub_->Content();
  ASSERT_FALSE(content.expired());
  EXPECT_TRUE(Close());
  AppRuntime::ReopenAfterTeardown();
  hub_->Files().Downloads(kOwner).SetProgress("another", 20); // a transfer's last word
  ASSERT_TRUE(AppRuntime::DrainWorkersThenUI());
  EXPECT_EQ(moved, 1);
  EXPECT_TRUE(content.expired()) << "nothing keeps the closed profile's files";
}

TEST_F(ChatFilesTeardownTest, WhatDownloadsByItselfFollowsThePolicyOfTheProfileAndItsChanges) {
  HubPolicyPrefs on_demand;
  on_demand.attachment_download_policy = AttachmentDownloadPolicy::OnDemand;
  ASSERT_NO_FATAL_FAILURE(Open(on_demand));
  FromBo("a", AnotherFile(kSmall));
  ASSERT_NO_FATAL_FAILURE(ExpectDownloads(0, "the person asks for each"));
  hub_->Apply(HubPolicyPrefs{});
  FromBo("b", AnotherFile(kSmall));
  ASSERT_NO_FATAL_FAILURE(ExpectDownloads(1, "a small one comes by itself"));
}

TEST_F(ChatFilesTeardownTest, OnAPhoneTheKindOfNetworkDecidesWhatALargeFileDoes) {
  hub_->SetHost({.mobile = true, .desktop = false});
  HubPolicyPrefs everything_on_wifi;
  everything_on_wifi.attachment_download_policy = AttachmentDownloadPolicy::AlwaysAuto;
  ASSERT_NO_FATAL_FAILURE(Open(everything_on_wifi));
  FromBo("a", AnotherFile(kLarge));
  ASSERT_NO_FATAL_FAILURE(ExpectDownloads(0, "no network known yet: it waits"));
  NetworkChange wifi;
  wifi.current.online = true;
  wifi.current.transport = NetworkTransport::Wifi;
  hub_->OnLocalNetworkChanged(wifi);
  ASSERT_NO_FATAL_FAILURE(ExpectDownloads(1, "Wi-Fi: it comes"));
}

TEST_F(ChatFilesTeardownTest, AsksAndOffersAreBoundWhileTheProfileIsOpen) {
  ASSERT_NO_FATAL_FAILURE(Open());
  const auto bound = [this]() {
    int found = 0;
    for (const auto& family : *runtimes_.system_controls.Snapshot()) {
      found += family.name == kFileAskFamily || family.name == kFileOfferFamily ? 1 : 0;
    }
    return found;
  };
  EXPECT_EQ(bound(), 2);
  EXPECT_TRUE(Close());
  EXPECT_EQ(bound(), 0);
}

TEST_F(ChatFilesTeardownTest, TheRelaysCopyOfADeletedMessageGoes) {
  ASSERT_NO_FATAL_FAILURE(Open());
  const ThreadMessage message = OurFileMessage(kSmall);
  EXPECT_EQ(relay_.Count("delete"), 0);
  hub_->Files().DeleteUploadedCopy(kOwner, message);
  EXPECT_EQ(relay_.Count("delete"), 1);
}

// What a page draws by: percents alone reach the rings' callback and nothing else; a file that came is a change of the
// chat and of the storage lists.
TEST_F(ChatFilesTeardownTest, PercentsAloneReachOnlyTheRingsAndAFileThatCameTheChatAndTheLists) {
  ASSERT_NO_FATAL_FAILURE(Open());
  const ThreadMessage message = OurFileMessage(kSmall);
  ASSERT_NO_FATAL_FAILURE(Drop(message));
  ASSERT_TRUE(AppRuntime::DrainWorkersThenUI());
  std::atomic<int> rings{0};
  std::atomic<int> chat{0};
  std::atomic<int> lists{0};
  hub_->Files().SetOnAttachmentProgress([&rings](const std::map<std::string, int>&) { ++rings; });
  hub_->Files().SetOnStoredAttachmentsChanged([&lists]() { ++lists; });
  hub_->MeshMessaging().SetOnMessagesChanged([&chat]() { ++chat; });
  (void)hub_->Files().TakeAttachmentChange();
  hub_->Files().Downloads(kOwner).SetProgress("a download", 10);
  ASSERT_TRUE(AppRuntime::DrainWorkersThenUI());
  EXPECT_EQ(rings, 1);
  EXPECT_EQ(chat, 0) << "no redraw of the chat for percents";
  EXPECT_EQ(lists, 0) << "no recount of the lists for percents";
  EXPECT_FALSE(hub_->Files().TakeAttachmentChange());

  hub_->Files().RequestAttachmentDownload(thread_id_, message.id);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
  while (chat == 0 || lists == 0) {
    ASSERT_LT(std::chrono::steady_clock::now(), deadline) << "chat=" << chat << " lists=" << lists;
    ASSERT_TRUE(AppRuntime::DrainWorkersThenUI());
  }
  EXPECT_TRUE(hub_->Files().TakeAttachmentChange());
  hub_->MeshMessaging().SetOnMessagesChanged(nullptr);
}

// What a tap opens is the message's own file, made from its stored bytes when no view is there yet, under its name.
TEST_F(ChatFilesTeardownTest, ATapOpensTheMessagesOwnFileUnderItsName) {
  ASSERT_NO_FATAL_FAILURE(Open());
  const ThreadMessage message = OurFileMessage(kSmall);
  const auto holds = [](const std::string& path) {
    std::ifstream in(PathFromUtf8(path), std::ios::binary);
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(in), {}) == std::vector<uint8_t>(kSmall, 0x42);
  };
  (void)WipeAllAttachmentViewCaches(
      data_dir_.string()); // as at every start and lock: the stored bytes are what is left
  bool made = false;
  const auto view = hub_->Files().AttachmentLocalPathForMessage(thread_id_, message.id, &made);
  ASSERT_TRUE(view.has_value());
  EXPECT_TRUE(made);
  EXPECT_TRUE(holds(*view)) << "the whole file, as sent";
  const auto open = hub_->Files().AttachmentOpenPathForMessage(thread_id_, message.id, &made);
  ASSERT_TRUE(open.has_value());
  EXPECT_FALSE(made) << "the view is there already";
  EXPECT_TRUE(holds(*open));
  EXPECT_NE(open->find("notes"), std::string::npos) << *open;
  const auto info = hub_->Files().AttachmentInfoForMessage(thread_id_, message.id);
  ASSERT_TRUE(info.has_value());
  EXPECT_EQ(info->mime, "text/plain");
  EXPECT_EQ(info->byte_length, kSmall);
}

// A picture has a preview beside it, which the chat draws: a tap opens the picture, never the preview.
TEST_F(ChatFilesTeardownTest, ATapOnAPictureOpensThePictureNeverItsPreview) {
  ASSERT_NO_FATAL_FAILURE(Open());
  std::vector<uint8_t> picture = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
  picture.resize(kSmall, 0x37);
  auto sent = std::make_shared<Sent>();
  hub_->Files().SendAttachmentAsync(thread_id_,
                                    OutgoingAttachment{.filename = "sea.png", .mime = "image/png", .bytes = picture},
                                    [sent](Roe<ThreadMessage> answer) {
                                      sent->answer.emplace(std::move(answer));
                                      sent->done.Set();
                                    });
  ASSERT_TRUE(sent->done.Wait());
  ASSERT_TRUE(*sent->answer) << sent->answer->error().message;
  const ThreadMessage message = **sent->answer;
  const std::string preview = AttachmentPosterPath(data_dir_.string(), thread_id_, HashOf(message));
  ASSERT_FALSE(preview.empty());
  std::filesystem::create_directories(PathFromUtf8(preview).parent_path());
  std::ofstream(PathFromUtf8(preview), std::ios::binary) << "a preview";
  const auto bytes_of = [](const std::string& path) {
    std::ifstream in(PathFromUtf8(path), std::ios::binary);
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(in), {});
  };
  for (const char* when : {"with its view there", "with its view to be made"}) {
    const auto view = hub_->Files().AttachmentLocalPathForMessage(thread_id_, message.id);
    const auto open = hub_->Files().AttachmentOpenPathForMessage(thread_id_, message.id);
    ASSERT_TRUE(view.has_value() && open.has_value()) << when;
    EXPECT_NE(*view, preview) << when;
    EXPECT_NE(*open, preview) << when;
    EXPECT_TRUE(bytes_of(*view) == picture) << when;
    EXPECT_TRUE(bytes_of(*open) == picture) << when;
    ASSERT_TRUE(std::filesystem::exists(PathFromUtf8(preview))) << when << ": the preview is beside it";
    for (const std::string& path : {*open, *view}) {
      std::filesystem::remove(PathFromUtf8(path));
    }
  }
}

} // namespace
} // namespace pp::messaging
