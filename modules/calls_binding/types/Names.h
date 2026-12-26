#pragma once
// The names `pp::calls_binding` code reads unqualified: pp-cpp-common's and pp-cpp-core's (core/types/CommonNames.h). The
// module turns calls' words into the records' and back, so it writes both with their namespace (`calls::`, `pricing::`).
#include "core/types/CommonNames.h"

namespace pp::calls_binding {
using namespace ::pp::core;
} // namespace pp::calls_binding
