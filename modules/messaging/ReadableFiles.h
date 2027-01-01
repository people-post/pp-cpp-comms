#pragma once

// Removing the readable (decrypted) files a session made: the views, the previews, the named copies.

#include <cstddef>
#include <filesystem>
#include <vector>

namespace pp::messaging {

/**
 * pp::RemoveFiles of `paths` (each entry on its own, a link as itself, held files waited for at most about 0.13 s for
 * the whole call), which also logs how many files stay, once. Returns that count; a view among them goes with the next
 * wipe (the next lock, or the next start). Not under a lock that other work waits for (the deletes' own serial lock is
 * fine).
 */
size_t RemoveReadableFiles(const std::vector<std::filesystem::path>& paths);

} // namespace pp::messaging
