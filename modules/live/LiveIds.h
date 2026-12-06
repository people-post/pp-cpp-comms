#pragma once

#include <string>
#include "live/types/Names.h"

namespace pp::live {

/** A session's id as its product names it (a call id; a show's join handle): opaque to live. */
using LiveSessionId = std::string;
/** Someone in a session as its product names them (an account id in calls; a mesh PeerId in broadcast): opaque. */
using LiveParticipantId = std::string;

} // namespace pp::live
