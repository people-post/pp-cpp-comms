// The view files (plaintext, for a session only) are removed at a lock, also when one of them cannot be just then.
#include "messaging/AttachmentCache.h"
#include "messaging/AttachmentPlatform.h"
#include "messaging/ReadableFiles.h"
#include "messaging/attachments/AttachmentContent.h"
#include "messaging/attachments/AttachmentFetchWorkflow.h"

#include "common/Logger.h"
#include "common/Utilities.h"
#include "common/runtime/AppRuntime.h"
#include "content/testing/InMemoryObjectIndex.h"
#include "conversation/testing/InMemoryConversationStore.h"
#include "core/crypto/AttachmentContentHash.h"
#include "core/crypto/CryptoConstants.h"
#include "delivery/types/MessagingLimits.h"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "messaging/types/Names.h"

namespace pp::messaging {
namespace {

/**
 * Keeps `file` from being removed: open elsewhere without delete sharing (Windows), its folder read-only (POSIX, so
 * the files beside it stay too; those in a folder beside it do not). It says so itself: a run that can remove the file
 * all the same (as root) fails here, not later. What it holds is given back at the end, whatever happens.
 */
class NotRemovable {
public:
  explicit NotRemovable(std::filesystem::path file) : file_(std::move(file)) {
#if defined(_WIN32)
    handle_ = CreateFileW(file_.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                          FILE_ATTRIBUTE_NORMAL, nullptr);
    EXPECT_NE(handle_, INVALID_HANDLE_VALUE);
#else
    std::filesystem::permissions(file_.parent_path(),
                                 std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec);
#endif
    std::error_code ec;
    EXPECT_FALSE(std::filesystem::remove(file_, ec)) << "the hold holds";
    EXPECT_TRUE(ec);
  }
  ~NotRemovable() { End(); }
  void End() {
#if defined(_WIN32)
    if (handle_ != INVALID_HANDLE_VALUE) {
      CloseHandle(std::exchange(handle_, INVALID_HANDLE_VALUE));
    }
#else
    std::error_code ec;
    std::filesystem::permissions(file_.parent_path(), std::filesystem::perms::owner_all, ec);
#endif
  }

private:
  std::filesystem::path file_;
#if defined(_WIN32)
  HANDLE handle_ = INVALID_HANDLE_VALUE;
#endif
};

/**
 * Runs what a test gives it when the cache's log says a picture was made (it must not log: the log is held); counts
 * the lines saying that files stay.
 */
struct CacheLog : logging::Handler {
  void emit(logging::Level, const std::string&, const std::string& message) override {
    std::function<void()> then;
    {
      std::lock_guard lock(mutex);
      stay_lines += message.find("could not be removed") != std::string::npos ? 1 : 0;
      if (message.find("image thumbnail ") != std::string::npos) {
        then = std::exchange(on_made, {});
      }
    }
    if (then) {
      then();
    }
  }
  int StayLines() {
    std::lock_guard lock(mutex);
    return stay_lines;
  }
  void OnMade(std::function<void()> run) {
    std::lock_guard lock(mutex);
    on_made = std::move(run);
    stay_lines = 0;
  }
  std::mutex mutex;
  std::function<void()> on_made;
  int stay_lines = 0;
};
CacheLog& Log() {
  static const std::shared_ptr<CacheLog> log = [] {
    auto made = std::make_shared<CacheLog>();
    logging::getLogger("AttachmentCache").addHandler(made);
    return made;
  }();
  return *log;
}

class ViewFilesRemovedTest : public ::testing::Test {
protected:
  void SetUp() override { std::filesystem::create_directories(dir_); }
  void TearDown() override {
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
  }
  std::filesystem::path View(const std::string& thread, const uint8_t fill) {
    auto path = StoreAttachmentViewBytes(dir_.string(), thread, std::vector<uint8_t>(kAttachmentContentHashSize, fill),
                                         "image/png", "a.png", ByteVector(100, fill));
    EXPECT_TRUE(path);
    return *path;
  }
  std::filesystem::path dir_ = std::filesystem::temp_directory_path() / ("pp_view_files_" + util::GenerateUuid());
};

TEST_F(ViewFilesRemovedTest, AFileThatCannotGoLeavesNoOtherBehind) {
  std::vector<std::filesystem::path> others;
  for (int n = 0; n < 6; ++n) {
    others.push_back(View("t" + std::to_string(n), static_cast<uint8_t>(n + 1)));
  }
  const std::filesystem::path held = View("held", 0x40);
  NotRemovable hold(held);
  const auto wiped = WipeAllAttachmentViewCaches(dir_.string());
  for (const auto& other : others) {
    EXPECT_FALSE(std::filesystem::exists(other)) << other.parent_path().parent_path().filename();
  }
  EXPECT_FALSE(wiped) << "said: one stays";
  hold.End();
  EXPECT_TRUE(WipeAllAttachmentViewCaches(dir_.string()));
  EXPECT_FALSE(std::filesystem::exists(held)) << "gone at the next wipe";
}

// The chats' database lies beside their folders: it is no chat, it stays, and nothing is waited for because of it.
TEST_F(ViewFilesRemovedTest, TheFilesBesideTheChatsAreLeftAlone) {
  const std::filesystem::path view = View("t", 0x40);
  const std::filesystem::path threads = view.parent_path().parent_path().parent_path();
  for (const char* name : {"profile.db", "profile.db-wal"}) {
    std::filesystem::copy_file(view, threads / name);
  }
  Log().OnMade({});
  EXPECT_TRUE(WipeAllAttachmentViewCaches(dir_.string()));
  EXPECT_EQ(Log().StayLines(), 0);
  EXPECT_FALSE(std::filesystem::exists(view));
  EXPECT_TRUE(std::filesystem::exists(threads / "profile.db"));
  EXPECT_TRUE(std::filesystem::exists(threads / "profile.db-wal"));
  // A path that goes through a file names nothing: gone, at the first try.
  EXPECT_EQ(RemoveReadableFiles({threads / "profile.db" / "blobs_view"},
                                [](std::chrono::milliseconds) { ADD_FAILURE() << "nothing to wait for"; }),
            0u);
}

// What was refused is tried again after 2, 4 … 64 ms, and only that long; let go in between, it goes.
TEST_F(ViewFilesRemovedTest, AFileHeldForAMomentGoesInTheSameWipe) {
  const std::filesystem::path held = View("held", 0x40);
  const std::filesystem::path other = View("other", 0x41);
  NotRemovable hold(held);
  int waits = 0;
  const size_t stay = RemoveReadableFiles({held.parent_path(), other.parent_path()}, [&](std::chrono::milliseconds) {
    EXPECT_FALSE(std::filesystem::exists(other)) << "not kept back by the one that is held";
    if (++waits == 6) {
      hold.End();
    }
  });
  EXPECT_EQ(stay, 0u);
  EXPECT_EQ(waits, 6);
  EXPECT_FALSE(std::filesystem::exists(held.parent_path()));
}

TEST_F(ViewFilesRemovedTest, TheWaitsAreForTheWholeCall) {
  std::vector<std::unique_ptr<NotRemovable>> holds;
  std::vector<std::filesystem::path> views;
  for (int n = 0; n < 4; ++n) {
    const std::filesystem::path held = View("held" + std::to_string(n), static_cast<uint8_t>(0x40 + n));
    holds.push_back(std::make_unique<NotRemovable>(held));
    views.push_back(held.parent_path());
  }
  std::chrono::milliseconds waited{0};
  EXPECT_EQ(RemoveReadableFiles(views, [&](const std::chrono::milliseconds pause) { waited += pause; }), 4u);
  EXPECT_EQ(waited.count(), 126);
}

// In one folder too, each file is tried on its own. (A file in a folder beside the held one: see NotRemovable.)
TEST_F(ViewFilesRemovedTest, AHeldFileKeepsNoneOfItsOwnChat) {
  const std::filesystem::path held = View("t", 0x40);
  std::vector<std::filesystem::path> others;
  for (int n = 0; n < 6; ++n) {
    const std::filesystem::path folder = held.parent_path() / ("copy" + std::to_string(n));
    std::filesystem::create_directories(folder / "in");
    for (const auto& path : {folder / "a.png", folder / "in" / "b.png"}) {
      std::filesystem::copy_file(held, path);
      others.push_back(path);
    }
  }
#if defined(_WIN32)
  for (int n = 0; n < 6; ++n) {
    others.push_back(View("t", static_cast<uint8_t>(n + 1)));
  }
#endif
  NotRemovable hold(held);
  EXPECT_EQ(RemoveReadableFiles({held.parent_path()}, [](std::chrono::milliseconds) {}), 1u);
  for (const auto& other : others) {
    EXPECT_FALSE(std::filesystem::exists(other)) << other.filename();
  }
  EXPECT_TRUE(std::filesystem::exists(held));
}

#if !defined(_WIN32) // making a link there needs a right a test run may not have
TEST_F(ViewFilesRemovedTest, ALinkGoesAsItself) {
  const std::filesystem::path kept = dir_ / "elsewhere";
  std::filesystem::create_directories(kept);
  std::filesystem::copy_file(View("t", 0x40), kept / "a.png");
  const std::filesystem::path views = View("t", 0x40).parent_path();
  std::filesystem::create_directory_symlink(kept, views / "link");
  EXPECT_EQ(RemoveReadableFiles({views}), 0u);
  EXPECT_FALSE(std::filesystem::exists(views));
  EXPECT_TRUE(std::filesystem::exists(kept / "a.png"));
}
#endif

// Clearing one chat goes through its three folders, and says when a file stays.
TEST_F(ViewFilesRemovedTest, ClearingAChatTakesWhatItCan) {
  const auto file_in = [&](const std::string& root) {
    std::filesystem::create_directories(root);
    const std::filesystem::path path = std::filesystem::path(root) / "a.bin";
    std::filesystem::copy_file(View("source", 0x01), path);
    return path;
  };
  const std::filesystem::path held = file_in((dir_ / "threads" / "t" / "blobs").string());
  const std::filesystem::path view = View("t", 0x40);
  const std::filesystem::path pending = file_in(AttachmentPendingCiphertextRoot(dir_.string(), "t"));
  NotRemovable hold(held);
  EXPECT_FALSE(WipeThreadAttachmentBlobs(dir_.string(), "t"));
  EXPECT_FALSE(std::filesystem::exists(view));
  EXPECT_FALSE(std::filesystem::exists(pending));
  hold.End();
  EXPECT_TRUE(WipeThreadAttachmentBlobs(dir_.string(), "t"));
  EXPECT_FALSE(std::filesystem::exists(held));
}

ByteVector TestDek() {
  return ByteVector(kDataEncryptionKeySize, 0xb1);
}

class ViewFilesOfTheWorkflowTest : public ViewFilesRemovedTest {
protected:
  void SetUp() override {
    ViewFilesRemovedTest::SetUp();
    AppRuntime::Initialize();
    workflow_.SetProfileDataDir(dir_.string());
    workflow_.SetContent(content_);
    ASSERT_TRUE(workflow_.SetDek(TestDek()));
    SetAttachmentPlatform(
        {.image_thumbnail_jpeg = [this](const std::vector<uint8_t>&, int) -> Roe<std::vector<uint8_t>> {
          workflow_.ClearDek(); // a lock while the preview is made: it is written after the lock's wipe
          return std::vector<uint8_t>{0xff, 0xd8, 0xff, 0xd9};
        }});
  }
  void TearDown() override {
    Log().OnMade({});
    AppRuntime::Shutdown();
    SetAttachmentPlatform({});
    ViewFilesRemovedTest::TearDown();
  }
  /** A stored picture, too large for its own view to stand in for the preview. */
  ContentRef Store(const uint8_t fill) {
    ContentRef fields;
    fields.mime = "image/png";
    fields.filename = "pic.png";
    fields.byte_length = kMaxDirectAttachmentBytes + 1;
    auto hash = AttachmentContentHash(ByteVector(100, fill));
    EXPECT_TRUE(hash);
    fields.content_hash = *hash;
    EXPECT_TRUE(SaveAttachmentPlaintext(*content_, *hash, fields.mime, ByteVector(100, fill), "pic.png", TestDek()));
    return fields;
  }
  std::filesystem::path Preview(const ContentRef& fields) const {
    return AttachmentPosterPath(dir_.string(), "t", fields.content_hash);
  }
  /** Holds the preview once it is written, before the job that made it takes it back. */
  void HoldTheNextPreview(const ContentRef& fields) {
    Log().OnMade([this, preview = Preview(fields)] {
      ASSERT_TRUE(std::filesystem::exists(preview));
      hold_.emplace(preview);
    });
  }

  std::shared_ptr<CasStore> content_ = MakeInMemoryIndexedCasStore(dir_.string(), "test");
  AttachmentFetchWorkflow workflow_;
  std::optional<NotRemovable> hold_;
};

// A preview made across a lock and held when the job that made it takes it back: tried again (that is what says it
// stays; the one try under the workflow's lock says nothing). The next lock takes it.
TEST_F(ViewFilesOfTheWorkflowTest, APreviewHeldAsItIsTakenBackIsTriedAgain) {
  const ContentRef fields = Store(0x30);
  HoldTheNextPreview(fields);
  workflow_.MaybeBuildImageThumbnail("t", fields, ByteVector(100, 0x30));
  EXPECT_TRUE(std::filesystem::exists(Preview(fields)));
  EXPECT_EQ(Log().StayLines(), 1);
  hold_.reset();
  workflow_.ClearDek();
  EXPECT_FALSE(std::filesystem::exists(Preview(fields)));
}

TEST_F(ViewFilesOfTheWorkflowTest, AChatsPreviewHeldAsItIsTakenBackIsTriedAgain) {
  const ContentRef fields = Store(0x31);
  HoldTheNextPreview(fields);
  workflow_.RequestChatPreview("t", fields);
  const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(30);
  while (Log().StayLines() < 1 && std::chrono::steady_clock::now() < until) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  EXPECT_EQ(Log().StayLines(), 1);
  AppRuntime::Shutdown(); // the job has ended: the hold is the test's again
  hold_.reset();
  workflow_.ClearDek();
  EXPECT_FALSE(std::filesystem::exists(Preview(fields)));
}

// Deleting a picture's stored bytes takes the copy made under its own name for another program, and its folder.
TEST_F(ViewFilesOfTheWorkflowTest, DeletingTheStoredBytesTakesTheNamedCopy) {
  InMemoryConversationStore store;
  ASSERT_TRUE(store.SetDek(TestDek()));
  const ContentRef fields = Store(0x32);
  const auto view = workflow_.EnsureLocalViewPath("t", fields.content_hash, fields.mime, fields.filename);
  ASSERT_TRUE(view);
  const std::filesystem::path named =
      AttachmentNamedOpenPath(dir_.string(), "t", fields.content_hash, fields.mime, fields.filename, *view);
  ASSERT_NE(named, std::filesystem::path(*view));
  ASSERT_TRUE(std::filesystem::exists(named));
  bool ended = false;
  workflow_.DeleteLocalAttachments(store, {{"t", fields.content_hash}},
                                   [&](StoredAttachmentDeleteResult) { ended = true; });
  ASSERT_TRUE(ended);
  EXPECT_FALSE(std::filesystem::exists(*view));
  EXPECT_FALSE(std::filesystem::exists(named));
  EXPECT_FALSE(std::filesystem::exists(named.parent_path()));
}

} // namespace
} // namespace pp::messaging
