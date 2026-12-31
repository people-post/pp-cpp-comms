#pragma once

// Removing the readable (decrypted) files a session made: the views, the previews, the named copies.

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <vector>

namespace pp::messaging {

/**
 * Removes `paths` — files, or folders with all that is in them; a link goes as itself, never what it points to. Each
 * file is tried on its own: one that is refused stops nothing. What was refused is tried again a few times, at most
 * about 0.13 s for the whole call (as AtomicFileWrite's replace waits): on Windows a file another program has open may
 * not be removed until it is closed.
 *
 * Returns how many files stay, and logs that count once; a view among them goes with the next wipe (the next lock, or
 * the next start). It may block for the waits: not under a lock that other work waits for (the deletes' own serial lock
 * is fine). `wait` stands in for the sleep in tests.
 */
size_t RemoveReadableFiles(const std::vector<std::filesystem::path>& paths,
                           const std::function<void(std::chrono::milliseconds)>& wait = {});

} // namespace pp::messaging
