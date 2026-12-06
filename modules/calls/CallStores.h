#pragma once

#include "core/crypto/IDekConsumer.h"
#include "calls/types/ICallMediaKeyStore.h"
#include "calls/ICallSessionStore.h"

#include <memory>
#include <vector>
#include "calls/types/Names.h"

namespace pp::calls {

/** A profile's call stores, as calls use them (CR024): ports only. The app's storage opens them; tests in memory. */
struct CallStores {
  std::unique_ptr<ICallSessionStore> sessions;
  std::unique_ptr<ICallMediaKeyStore> media_keys;
  /** The stores above that are encrypted at rest: the app hands them the profile's data key. */
  std::vector<IDekConsumer*> at_rest;
};

} // namespace pp::calls
