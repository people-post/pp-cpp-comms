// The tolerant-receive conformance cases (testing/TolerantReceiveConformance.h) on the in-memory thread store
// messaging's tests use; the app runs the same on its SQLite store.
#include "conversation/testing/InMemoryConversationStore.h"
#include "messaging/testing/TolerantReceiveConformance.h"

#include <memory>
#include "messaging/types/Names.h"

namespace pp::messaging {
namespace {

/** The chats in memory: a restart keeps the same store. */
class MemoryThreads : public ThreadBackend {
public:
  IThreadStore& Store() override { return store_; }
  void Reopen() override {}

private:
  InMemoryConversationStore store_;
};

INSTANTIATE_TEST_SUITE_P(Memory, TolerantReceiveConformance,
                         ::testing::Values(ThreadStoreKind{"Memory", [] { return std::make_unique<MemoryThreads>(); }}),
                         ThreadStoreKindName);

} // namespace
} // namespace pp::messaging
