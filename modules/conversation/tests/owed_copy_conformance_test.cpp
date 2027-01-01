// The owed copies' store cases (testing/OwedCopyConformance.h) on the in-memory store; the app runs the same on its own.
#include "conversation/OwedCopyMemory.h"
#include "conversation/testing/OwedCopyConformance.h"

#include <memory>
#include "conversation/types/Names.h"

namespace pp::conversation {
namespace {

INSTANTIATE_TEST_SUITE_P(Memory, OwedCopyConformance,
                         ::testing::Values(OwedCopyKind{"Memory", [] { return std::make_shared<OwedCopyMemory>(); }}),
                         OwedCopyKindName);

} // namespace
} // namespace pp::conversation
