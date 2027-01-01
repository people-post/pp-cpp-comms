// The mentions store's cases (testing/ThreadMentionsConformance.h) on the in-memory store; the app runs the same on its
// own.
#include "messaging/testing/InMemoryMessagingStores.h"
#include "messaging/testing/ThreadMentionsConformance.h"

#include <memory>
#include "messaging/types/Names.h"

namespace pp::messaging {
namespace {

INSTANTIATE_TEST_SUITE_P(Memory, ThreadMentionsConformance,
                         ::testing::Values(ThreadMentionsKind{
                             "Memory", [] { return std::make_shared<InMemoryThreadMentionsStore>(); }}),
                         ThreadMentionsKindName);

} // namespace
} // namespace pp::messaging
