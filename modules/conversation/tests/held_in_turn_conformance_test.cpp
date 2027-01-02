// How far the numbers of a chat are held (testing/HeldInTurnConformance.h) on the in-memory store, which answers as
// IThreadSync does by itself; the app runs the same on its own.
#include "conversation/testing/HeldInTurnConformance.h"
#include "conversation/testing/InMemoryConversationStore.h"

#include <memory>
#include "conversation/types/Names.h"

namespace pp::conversation {
namespace {

INSTANTIATE_TEST_SUITE_P(Memory, HeldInTurnConformance,
                         ::testing::Values(HeldInTurnKind{
                             "Memory", [] { return std::make_shared<InMemoryConversationStore>(); }}),
                         HeldInTurnKindName);

} // namespace
} // namespace pp::conversation
