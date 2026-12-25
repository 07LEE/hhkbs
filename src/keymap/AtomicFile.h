#pragma once
#include <filesystem>
#include <string_view>

namespace hhkbs::keymap {

// Writes `data` to a new file next to `path`, flushes it, and puts it at `path` in one step, so a write that fails or
// is cut short never leaves `path` half written, and what was at `path` before is kept until the new file is whole.
// The new file can be read and written by its owner only: the owner of its folder when run as root. With `overwrite` false an existing file at `path`, a
// dangling symbolic link included, is refused instead of replaced. Throws std::system_error.
void writeFileAtomically(const std::filesystem::path& path, std::string_view data, bool overwrite);

// Run as root (with sudo, in the home folder of the user who ran it), gives a file or folder just made to the owner of
// the folder it is in, who could not use it otherwise. Does nothing for anyone else, and leaves it as it is where
// that is refused. With `fd`, the open file behind `path`, that file is given, whatever the name points at by then.
void giveToFolderOwner(const std::filesystem::path& path, int fd = -1);

}  // namespace hhkbs::keymap
