#include "faststore/FileStore.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>

#include <algorithm>
#include <cerrno>
#include <memory>
#include <system_error>
#include <utility>
#include <vector>

namespace faststore {
namespace {

constexpr std::string_view kTempPrefix = ".tmp-";
constexpr off_t kFlushStep = 8 * 1024 * 1024;

struct CloseDir {
    void operator()(DIR* dir) const { ::closedir(dir); }
};
using UniqueDir = std::unique_ptr<DIR, CloseDir>;

[[noreturn]] void fail(const std::string& what) {
    throw std::system_error(errno, std::generic_category(), what);
}

// Calls `visit(name)` for every directory entry. Returns 0 or an errno.
template <typename Visit>
int forEachEntry(int dirFd, Visit visit) {
    // A fresh descriptor: the read position belongs to the open file, so sharing one
    // would make two listings at the same time skip each other's entries.
    UniqueFd fd(::openat(dirFd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (!fd) {
        return errno;
    }
    UniqueDir dir(::fdopendir(fd.get()));
    if (!dir) {
        return errno;
    }
    fd.release();  // closedir() closes it now
    for (;;) {
        errno = 0;  // the only way to tell the end of the folder from an error
        const dirent* entry = ::readdir(dir.get());
        if (entry == nullptr) {
            return errno;
        }
        visit(std::string(entry->d_name));
    }
}

int syncFd(int fd) {
    while (::fsync(fd) != 0) {
        if (errno != EINTR) {
            return errno;
        }
    }
    return 0;
}

std::string makeEtag(const struct stat& info) {
    return '"' + std::to_string(info.st_ino) + '-' + std::to_string(info.st_size) + '-' +
           std::to_string(info.st_mtim.tv_sec) + '.' + std::to_string(info.st_mtim.tv_nsec) + '"';
}

}  // namespace

bool isValidFileName(std::string_view name) {
    if (name.empty() || name.size() > 255 || name.front() == '.') {
        return false;
    }
    return std::all_of(name.begin(), name.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
               c == '.' || c == '_' || c == '-';
    });
}

// ---------------------------------------------------------------- Upload

Upload::~Upload() { discard(); }

Upload::Upload(Upload&& other) noexcept
    : dirFd_(std::exchange(other.dirFd_, -1)),
      fd_(std::move(other.fd_)),
      written_(other.written_),
      flushed_(other.flushed_),
      tempName_(std::exchange(other.tempName_, {})),
      finalName_(std::exchange(other.finalName_, {})) {}

Upload& Upload::operator=(Upload&& other) noexcept {
    if (this != &other) {
        discard();
        dirFd_ = std::exchange(other.dirFd_, -1);
        fd_ = std::move(other.fd_);
        written_ = other.written_;
        flushed_ = other.flushed_;
        tempName_ = std::exchange(other.tempName_, {});
        finalName_ = std::exchange(other.finalName_, {});
    }
    return *this;
}

void Upload::discard() noexcept {
    if (!tempName_.empty()) {
        ::unlinkat(dirFd_, tempName_.c_str(), 0);
        tempName_.clear();
    }
    fd_.reset();
}

int Upload::write(const char* data, std::size_t size) {
    while (size > 0) {
        const ssize_t n = ::write(fd_.get(), data, size);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return errno;
        }
        data += n;
        size -= static_cast<std::size_t>(n);
        written_ += n;
    }
    // Ask the kernel to start writing now. Otherwise gigabytes pile up in memory, and
    // the final fsync() holds a worker until all of it is on disk. This is only a hint
    // (fsync() is what guarantees the data), so a failure doesn't matter.
    if (written_ - flushed_ >= kFlushStep) {
        (void)::sync_file_range(fd_.get(), flushed_, written_ - flushed_, SYNC_FILE_RANGE_WRITE);
        flushed_ = written_;
    }
    return 0;
}

int Upload::commit(bool& created) {
    if (!fd_ || tempName_.empty()) {
        return EBADF;
    }
    // Data first, name second. The other way round, a power cut could leave the
    // final name pointing at an empty file.
    if (const int error = syncFd(fd_.get())) {
        return error;
    }

    // NOREPLACE tells us in one atomic step whether the name was new.
    created = true;
    int result = ::renameat2(dirFd_, tempName_.c_str(), dirFd_, finalName_.c_str(), RENAME_NOREPLACE);
    if (result != 0 && (errno == EEXIST || errno == EINVAL || errno == ENOSYS)) {
        // Taken, or the filesystem lacks NOREPLACE. A plain rename replaces atomically.
        struct stat info {};
        created = ::fstatat(dirFd_, finalName_.c_str(), &info, AT_SYMLINK_NOFOLLOW) != 0;
        result = ::renameat(dirFd_, tempName_.c_str(), dirFd_, finalName_.c_str());
    }
    if (result != 0) {
        return errno;
    }
    tempName_.clear();  // it is the real file now: discard() must not remove it
    fd_.reset();
    return syncFd(dirFd_);  // the new name lives in the folder, so that needs syncing too
}

// ---------------------------------------------------------------- FileStore

FileStore::FileStore(const std::string& root) {
    if (::mkdir(root.c_str(), 0700) != 0 && errno != EEXIST) {
        fail("cannot create " + root);
    }
    dir_.reset(::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (!dir_) {
        fail("cannot open " + root);
    }
    // A second server on this folder would delete our unfinished uploads below.
    if (::flock(dir_.get(), LOCK_EX | LOCK_NB) != 0) {
        fail("folder already in use: " + root);
    }
    std::vector<std::string> stale;
    const int error = forEachEntry(dir_.get(), [&](std::string name) {
        if (name.compare(0, kTempPrefix.size(), kTempPrefix) == 0) {
            stale.push_back(std::move(name));
        }
    });
    if (error != 0) {
        errno = error;
        fail("cannot read " + root);
    }
    for (const std::string& name : stale) {
        ::unlinkat(dir_.get(), name.c_str(), 0);
    }
}

int FileStore::open(std::string_view name, OpenedFile& out) const {
    if (!isValidFileName(name)) {
        return EINVAL;
    }
    // O_NOFOLLOW refuses symlinks. O_NONBLOCK keeps open() from waiting on a FIFO.
    UniqueFd fd(::openat(dir_.get(), std::string(name).c_str(),
                         O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    if (!fd) {
        return (errno == ELOOP || errno == ENXIO) ? ENOENT : errno;
    }
    // Ask the descriptor, not the name: the name could point elsewhere by now.
    struct stat info {};
    if (::fstat(fd.get(), &info) != 0) {
        return errno;
    }
    if (!S_ISREG(info.st_mode)) {
        return ENOENT;
    }
    out.fd = std::move(fd);
    out.size = static_cast<std::uint64_t>(info.st_size);
    out.etag = makeEtag(info);
    return 0;
}

int FileStore::remove(std::string_view name) const {
    if (!isValidFileName(name)) {
        return EINVAL;
    }
    const std::string path(name);
    struct stat info {};
    if (::fstatat(dir_.get(), path.c_str(), &info, AT_SYMLINK_NOFOLLOW) != 0) {
        return errno;
    }
    if (!S_ISREG(info.st_mode)) {
        return ENOENT;
    }
    if (::unlinkat(dir_.get(), path.c_str(), 0) != 0) {
        return errno;
    }
    return syncFd(dir_.get());  // or a power cut could bring the file back
}

int FileStore::beginUpload(std::string_view name, std::uint64_t size, Upload& out) {
    if (!isValidFileName(name)) {
        return EINVAL;
    }
    struct stat existing {};
    if (::fstatat(dir_.get(), std::string(name).c_str(), &existing, AT_SYMLINK_NOFOLLOW) == 0 &&
        !S_ISREG(existing.st_mode)) {
        return EINVAL;  // better now than after receiving gigabytes
    }
    struct statvfs space {};
    if (::fstatvfs(dir_.get(), &space) != 0) {
        return errno;
    }
    if (size / space.f_frsize >= space.f_bavail) {
        return ENOSPC;
    }

    Upload upload;
    std::string temp(kTempPrefix);
    temp += std::to_string(nextTemp_.fetch_add(1, std::memory_order_relaxed));
    upload.fd_.reset(::openat(dir_.get(), temp.c_str(),
                              O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
    if (!upload.fd_) {
        return errno;
    }
    upload.dirFd_ = dir_.get();
    upload.tempName_ = std::move(temp);
    upload.finalName_ = std::string(name);
    out = std::move(upload);
    return 0;
}

int FileStore::listJson(std::string& out) const {
    std::vector<std::pair<std::string, std::uint64_t>> files;
    const int error = forEachEntry(dir_.get(), [&](std::string name) {
        struct stat info {};
        if (isValidFileName(name) &&
            ::fstatat(dir_.get(), name.c_str(), &info, AT_SYMLINK_NOFOLLOW) == 0 &&
            S_ISREG(info.st_mode)) {
            files.emplace_back(std::move(name), static_cast<std::uint64_t>(info.st_size));
        }
    });
    if (error != 0) {
        return error;
    }
    std::sort(files.begin(), files.end());

    // Valid names contain nothing that JSON would need escaped.
    out = "[";
    for (const auto& [name, size] : files) {
        if (out.size() > 1) {
            out += ',';
        }
        out += "{\"name\":\"" + name + "\",\"size\":" + std::to_string(size) + '}';
    }
    out += ']';
    return 0;
}

}  // namespace faststore
