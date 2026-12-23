#pragma once

#include "live/LiveMobility.h"
#include "live/types/Names.h"

namespace pp::live {

/**
 * This device's network changed, in live's words (calls-through-live CT003): what it is attached to now, whether the
 * attachment changed, and whether the mesh moved (its links are probed again). With no mesh decision to give (the mesh
 * not running), `changed` and `moved` stay false and only the attachment is news.
 */
struct LiveNetworkChange {
  MobilityAttachment attachment;
  bool changed = false;
  bool moved = false;
};

} // namespace pp::live
