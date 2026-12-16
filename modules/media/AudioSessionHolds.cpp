#include "media/AudioSession.h"

#include <atomic>
#include "media/types/Names.h"

namespace pp::media {
namespace {

std::atomic<bool> g_diagnostics{false};

} // namespace

namespace AudioSession {

void SetDiagnosticsEnabled(const bool enabled) {
  g_diagnostics.store(enabled, std::memory_order_relaxed);
}

bool DiagnosticsEnabled() {
  return g_diagnostics.load(std::memory_order_relaxed);
}

} // namespace AudioSession

} // namespace pp::media
