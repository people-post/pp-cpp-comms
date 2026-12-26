#pragma once
// The names `pp::voice_binding` code reads unqualified (transitional): pp-cpp-common's and pp-cpp-core's
// (core/types/CommonNames.h), messaging's (its voice ports) and media's (the devices behind them).
#include "core/types/CommonNames.h"
#include "media/types/Names.h"
#include "messaging/types/Names.h"

namespace pp::voice_binding {
using namespace ::pp::core;
using namespace ::pp::media;
using namespace ::pp::messaging;
} // namespace pp::voice_binding
