#pragma once

#include "live/types/MediaSessionsOwner.h"
#include "common/runtime/AppRuntime.h"
#include "live/types/Names.h"

#include <optional>
#include <type_traits>
#include <utility>

namespace pp::live {

/**
 * Run `run` on the media sessions' owner and return its result. Live's components and the products' paths run there
 * (their runners dispatch to them); a test that stands in for the runner drives them the same way.
 */
template <typename F>
auto OnMediaSessionsOwner(F&& run) -> decltype(run()) {
  using R = decltype(run());
  if constexpr (std::is_void_v<R>) {
    AppRuntime::RunAndWait(kMediaSessionsOwner, [&]() { run(); });
  } else {
    std::optional<R> result;
    AppRuntime::RunAndWait(kMediaSessionsOwner, [&]() { result.emplace(run()); });
    return std::move(*result);
  }
}

} // namespace pp::live
