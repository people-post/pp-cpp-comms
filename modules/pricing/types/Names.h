#pragma once
// The names `pp::pricing` code reads unqualified (transitional): pp-cpp-common's and pp-cpp-core's
// (core/types/CommonNames.h), and the modules below it. Each module carries its own, so none depends on an app's
// namespace bridge; qualifying the names (`delivery::Foo`, CS002) can replace these directives module by module later.
#include "core/types/CommonNames.h"
#include "content/types/Names.h"
#include "delivery/types/Names.h"

namespace pp::pricing {
using namespace ::pp::core;
using namespace ::pp::content;
using namespace ::pp::delivery;
} // namespace pp::pricing
