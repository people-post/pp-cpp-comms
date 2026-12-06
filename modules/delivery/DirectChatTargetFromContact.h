#pragma once

#include "core/people/ContactTypes.h"
#include "delivery/types/MessageRecordTypes.h"
#include "delivery/types/Names.h"

namespace pp::delivery {

DirectChatTarget DirectChatTargetFromContact(const Contact& contact, ThreadChannel channel);

} // namespace pp::delivery
