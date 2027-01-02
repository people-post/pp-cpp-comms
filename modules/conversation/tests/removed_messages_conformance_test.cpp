// What is remembered of a chat cleared or deleted (testing/RemovedMessagesConformance.h) on the in-memory store; the app
// runs the same on its own.
#include "conversation/testing/RemovedMessagesConformance.h"
#include "conversation/testing/InMemoryConversationStore.h"

#include <memory>
#include "conversation/types/Names.h"

namespace pp::conversation {
namespace {

INSTANTIATE_TEST_SUITE_P(Memory, RemovedMessagesConformance,
                         RemovedMessagesCases({"Memory", [] { return std::make_shared<InMemoryConversationStore>(); }}),
                         RemovedMessagesCaseName);

} // namespace
} // namespace pp::conversation
