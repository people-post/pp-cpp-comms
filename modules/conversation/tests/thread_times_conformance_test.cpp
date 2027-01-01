// The thread store's cases on a message's times and place (testing/ThreadTimesConformance.h) on the in-memory store; the
// app runs the same on its own.
#include "conversation/testing/InMemoryConversationStore.h"
#include "conversation/testing/ThreadTimesConformance.h"

#include <memory>
#include "conversation/types/Names.h"

namespace pp::conversation {
namespace {

INSTANTIATE_TEST_SUITE_P(Memory, ThreadTimesConformance,
                         ::testing::Values(ThreadTimesKind{
                             "Memory", [] { return std::make_shared<InMemoryConversationStore>(); }}),
                         ThreadTimesKindName);

} // namespace
} // namespace pp::conversation
