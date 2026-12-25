#pragma once

#include <cstddef>

// Shortens the log file behind the descriptor when it is larger than limit bytes. Returns
// true when it did, and all of the kept part is in it.
bool shortenLogFile(int fd, size_t limit);

// Keeps the log of a GS started by boot_selection.sh below its limit.
void limitLinuxLogSize();
