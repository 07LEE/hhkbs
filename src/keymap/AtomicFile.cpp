#include "keymap/AtomicFile.h"
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <vector>

namespace hhkbs::keymap {
namespace {

[[noreturn]] void fail(const char* what, const int error = errno)
{
    throw std::system_error(error, std::generic_category(), what);
}

// Puts the finished file at `path` without replacing anything. Renaming with RENAME_NOREPLACE needs nothing from the
// file system but that; a hard link is the older way and is tried where the rename is not supported.
void putInPlaceWithoutReplacing(const char* temporary, const std::filesystem::path& path)
{
#ifdef RENAME_NOREPLACE
    if (::renameat2(AT_FDCWD, temporary, AT_FDCWD, path.c_str(), RENAME_NOREPLACE) == 0) return;
    if (errno == EEXIST) fail("Save file");
    if (errno != ENOSYS && errno != EINVAL && errno != ENOTSUP && errno != EOPNOTSUPP) fail("Save file");
#endif
    // link() refuses an existing target, including a dangling symlink.
    if (::link(temporary, path.c_str()) != 0) fail("Save file");
    ::unlink(temporary);
}

// Makes the new name in the folder survive a loss of power: the file's data was flushed, but the folder entry that
// points at it is only on disk once the folder is flushed too.
void flushFolder(const std::filesystem::path& path)
{
    const auto folder = path.parent_path().empty() ? std::filesystem::path(".") : path.parent_path();
    const int fd = ::open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) fail("Flush folder");
    const int result = ::fsync(fd);
    const int error = errno;
    ::close(fd);
    if (result != 0) fail("Flush folder", error);
}

}  // namespace

void giveToFolderOwner(const std::filesystem::path& path, const int fd)
{
    if (::getuid() != 0) return;
    const auto folder = path.parent_path().empty() ? std::filesystem::path(".") : path.parent_path();
    struct stat info{};
    if (::stat(folder.c_str(), &info) != 0) return;
    // A file system can refuse this (NFS that squashes root, for one); what was made is still worth keeping.
    static_cast<void>(fd >= 0 ? ::fchown(fd, info.st_uid, info.st_gid)
                              : ::lchown(path.c_str(), info.st_uid, info.st_gid));
}

void writeFileAtomically(const std::filesystem::path& path, const std::string_view data, const bool overwrite)
{
    auto pattern = path.string() + ".tmp.XXXXXX";
    std::vector<char> name(pattern.begin(), pattern.end());
    name.push_back('\0');
    int fd = ::mkstemp(name.data());  // created for its owner alone, and never an existing file
    if (fd < 0) fail("Create file");
    try {
        std::size_t offset = 0;
        while (offset < data.size()) {
            const auto count = ::write(fd, data.data() + offset, data.size() - offset);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) fail("Write file");
            offset += static_cast<std::size_t>(count);
        }
        giveToFolderOwner(name.data(), fd);
        if (::fsync(fd) != 0) fail("Flush file");
        const int closeResult = ::close(fd);
        fd = -1;
        if (closeResult != 0) fail("Close file");
        if (overwrite) {
            if (::rename(name.data(), path.c_str()) != 0) fail("Replace file");
        } else {
            putInPlaceWithoutReplacing(name.data(), path);
        }
        flushFolder(path);
    } catch (...) {
        if (fd >= 0) ::close(fd);
        ::unlink(name.data());
        throw;
    }
}

}  // namespace hhkbs::keymap
