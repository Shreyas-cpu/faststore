#pragma once

#include <sys/types.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "faststore/UniqueFd.hpp"

namespace faststore {

// Letters, digits, '.', '_' and '-' only; 1 to 255 characters; must not start with
// a dot (which also rules out "." and "..").
bool isValidFileName(std::string_view name);

// A file opened for reading, with the metadata taken from that same descriptor.
struct OpenedFile {
    UniqueFd fd;
    std::uint64_t size = 0;
    std::string etag;  // quoted; built from inode, size and mtime (nanoseconds)
};

class FileStore;

// An upload in progress. Data goes to a hidden temp file; commit() makes it visible
// in one step. If it is destroyed before a successful commit(), the temp file is
// removed. The FileStore must outlive it. Movable, not copyable.
class Upload {
public:
    Upload() = default;
    ~Upload();
    Upload(Upload&& other) noexcept;
    Upload& operator=(Upload&& other) noexcept;
    Upload(const Upload&) = delete;
    Upload& operator=(const Upload&) = delete;

    explicit operator bool() const { return static_cast<bool>(fd_); }

    // Writes everything (handles EINTR and short writes). Returns 0 or an errno.
    int write(const char* data, std::size_t size);

    // fsync(file), renameat(temp, final), fsync(directory). Returns 0 or an errno.
    // `created` is true if the name did not exist before.
    int commit(bool& created);

private:
    friend class FileStore;
    void discard() noexcept;

    int dirFd_ = -1;  // borrowed from FileStore
    UniqueFd fd_;
    off_t written_ = 0;
    off_t flushed_ = 0;  // writing to disk has been started up to here
    std::string tempName_;
    std::string finalName_;
};

// Files in one flat folder. Every access is relative to a directory descriptor
// (openat and friends) and refuses symlinks. Safe to use from several threads.
class FileStore {
public:
    // Creates the folder if needed (mode 0700) and deletes temp files left by a crash.
    // Throws std::system_error if the folder can't be used.
    explicit FileStore(const std::string& root);

    // All return 0 or an errno. Invalid names give EINVAL. Anything that is not a
    // regular file (symlink, folder, FIFO) is reported as ENOENT. Must not block
    // when the name is a FIFO.
    int open(std::string_view name, OpenedFile& out) const;
    int remove(std::string_view name) const;

    // Starts an upload. Returns EINVAL if the name belongs to something that is not a
    // regular file, and ENOSPC early if `size` bytes clearly won't fit.
    int beginUpload(std::string_view name, std::uint64_t size, Upload& out);

    // JSON such as [{"name":"a.txt","size":3}], sorted by name. Skips hidden files,
    // invalid names and anything that is not a regular file.
    int listJson(std::string& out) const;

private:
    UniqueFd dir_;
    std::atomic<std::uint64_t> nextTemp_{0};
};

}  // namespace faststore
