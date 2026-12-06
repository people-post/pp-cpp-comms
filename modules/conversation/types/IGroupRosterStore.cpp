#include "conversation/types/IGroupRosterStore.h"
#include "conversation/types/Names.h"

namespace pp::conversation {

std::unique_lock<std::recursive_mutex> IGroupRosterStore::LockForUpdate() {
  static std::recursive_mutex mutex;
  return std::unique_lock<std::recursive_mutex>(mutex);
}

} // namespace pp::conversation
