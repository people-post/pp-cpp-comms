// A cleared private chat's floor (testing/ClearedFloorConformance.h) on the in-memory store; the app runs the same on
// its own.
#include "conversation/testing/ClearedFloorConformance.h"
#include "conversation/testing/InMemoryConversationStore.h"

#include <memory>
#include "conversation/types/Names.h"

namespace pp::conversation {
namespace {

INSTANTIATE_TEST_SUITE_P(Memory, ClearedFloorConformance,
                         ::testing::Values(ClearedFloorKind{
                             "Memory", [] { return std::make_shared<InMemoryConversationStore>(); },
                             [](IThreadStore& store) {
                               return std::make_shared<InMemoryPeerSessions>(
                                   dynamic_cast<InMemoryConversationStore&>(store));
                             }}),
                         ClearedFloorKindName);

} // namespace
} // namespace pp::conversation
