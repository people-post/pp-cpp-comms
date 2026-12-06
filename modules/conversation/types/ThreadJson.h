#pragma once

#include "conversation/types/ThreadRecordTypes.h"
#include "common/Value.h"

#include <string>
#include "conversation/types/Names.h"

namespace pp::conversation {

std::string ThreadKindToString(ThreadKind kind);
ThreadKind ThreadKindFromString(const std::string& value);

pp::common::Object ThreadToJson(const Thread& thread);
Thread ThreadFromJson(const pp::common::Object& json);

} // namespace pp::conversation
