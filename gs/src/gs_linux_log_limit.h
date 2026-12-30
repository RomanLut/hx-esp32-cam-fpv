#pragma once

#include <cstddef>

// Shortens the log file behind the descriptor when it is larger than limit bytes. Returns
// true when it did, and all of the kept part is in it.
bool shortenLogFile(int fd, size_t limit);
