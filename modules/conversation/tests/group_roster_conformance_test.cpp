// The roster conformance cases (testing/GroupRosterConformance.h) on the in-memory roster conversation's tests use; the
// app runs the same on its SQLite store.
#include "conversation/testing/GroupRosterConformance.h"
#include "conversation/testing/InMemoryConversationStore.h"
#include "conversation/testing/InMemoryGroupStores.h"

#include <memory>
#include "conversation/types/Names.h"

namespace pp::conversation {
namespace {

/** One roster in memory: every store over it is the same one. */
class MemoryRosters : public RosterBackend {
public:
  std::shared_ptr<IGroupRosterStore> Open() override { return {std::shared_ptr<void>(), &rosters_}; }

private:
  InMemoryConversationStore threads_;
  InMemoryGroupRosterStore rosters_{threads_};
};

INSTANTIATE_TEST_SUITE_P(Memory, GroupRosterConformance,
                         ::testing::Values(RosterKind{"Memory", [] { return std::make_unique<MemoryRosters>(); }}),
                         RosterKindName);

} // namespace
} // namespace pp::conversation
