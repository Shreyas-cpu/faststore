#include "faststore/FileStore.hpp"
#include "faststore/UniqueFd.hpp"

#include <gtest/gtest.h>

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace faststore {
namespace {

void removeDirRecursive(const std::string& path) {
    DIR* dir = ::opendir(path.c_str());
    if (dir == nullptr) {
        ::unlink(path.c_str());
        return;
    }
    while (const struct dirent* ent = ::readdir(dir)) {
        if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        const std::string child = path + "/" + ent->d_name;
        struct stat st {};
        if (::lstat(child.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
            removeDirRecursive(child);
        } else {
            ::unlink(child.c_str());
        }
    }
    ::closedir(dir);
    ::rmdir(path.c_str());
}

std::vector<std::string> listDirEntries(const std::string& path) {
    std::vector<std::string> entries;
    DIR* dir = ::opendir(path.c_str());
    if (dir == nullptr) {
        return entries;
    }
    while (const struct dirent* ent = ::readdir(dir)) {
        if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        entries.emplace_back(ent->d_name);
    }
    ::closedir(dir);
    return entries;
}

std::string readAllFd(int fd) {
    std::string out;
    char buf[4096];
    for (;;) {
        const ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n > 0) {
            out.append(buf, static_cast<std::size_t>(n));
        } else if (n == 0) {
            break;
        } else if (errno != EINTR) {
            ADD_FAILURE() << "read failed: " << std::strerror(errno);
            break;
        }
    }
    return out;
}

class FileStoreTest : public ::testing::Test {
protected:
    void SetUp() override {
        char tmpl[] = "/tmp/faststore_test_XXXXXX";
        char* created = ::mkdtemp(tmpl);
        ASSERT_NE(created, nullptr) << std::strerror(errno);
        dirPath_ = created;
    }

    void TearDown() override {
        if (!dirPath_.empty()) {
            removeDirRecursive(dirPath_);
        }
    }

    std::string dirPath_;
};

// --- Name validation ---

TEST(FileStoreNameValidation, TableChecksAllowedAndDisallowedNames) {
    struct Case {
        std::string name;
        bool valid;
    };

    const std::vector<Case> cases = {
        {"a", true},
        {"a.txt", true},
        {"A_Z-0.9", true},
        {"archive.tar.gz", true},
        {"a..b", true},
        {"trailing.", true},
        {"123", true},
        {std::string(255, 'x'), true},

        {"", false},
        {".", false},
        {"..", false},
        {".hidden", false},
        {".a", false},
        {"..a", false},
        {"a/b", false},
        {"/a", false},
        {"a/", false},
        {"a\\b", false},
        {"a b", false},
        {"a\tb", false},
        {"a\nb", false},
        {std::string("a\0b", 3), false},
        {"a:b", false},
        {"a*b", false},
        {"a?b", false},
        {"caf\xC3\xA9", false},
        {std::string(256, 'x'), false},
    };

    for (const auto& tc : cases) {
        EXPECT_EQ(isValidFileName(tc.name), tc.valid) << "name='" << tc.name << "'";
    }
}

TEST_F(FileStoreTest, InvalidNamesReturnEinvalAcrossOperations) {
    FileStore store(dirPath_);
    const std::vector<std::string> badNames = {"", ".", "..", ".secret", "dir/file", "bad name"};

    for (const auto& name : badNames) {
        OpenedFile opened;
        EXPECT_EQ(store.open(name, opened), EINVAL);
        EXPECT_EQ(store.remove(name), EINVAL);

        Upload upload;
        EXPECT_EQ(store.beginUpload(name, 10, upload), EINVAL);
        EXPECT_FALSE(static_cast<bool>(upload));
    }
}

// --- Construction and stale temp cleanup ---

TEST_F(FileStoreTest, CreatesMissingRootWith0700AndThrowsWhenUnusable) {
    const std::string sub = dirPath_ + "/nested_root";
    {
        FileStore store(sub);
        struct stat st {};
        ASSERT_EQ(::stat(sub.c_str(), &st), 0);
        EXPECT_TRUE(S_ISDIR(st.st_mode));
        EXPECT_EQ(st.st_mode & 0777, 0700);
    }

    const std::string regularFile = dirPath_ + "/not_a_dir";
    const UniqueFd fd(::open(regularFile.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0600));
    ASSERT_TRUE(static_cast<bool>(fd));
    EXPECT_THROW(FileStore{regularFile}, std::system_error);
}

TEST_F(FileStoreTest, CleansUpStaleTempFilesOnStartupWithoutTouchingCommittedFiles) {
    // Seed one committed file before simulating a crashed upload.
    {
        FileStore store(dirPath_);
        Upload u;
        ASSERT_EQ(store.beginUpload("keep.txt", 4, u), 0);
        ASSERT_EQ(u.write("keep", 4), 0);
        bool created = false;
        ASSERT_EQ(u.commit(created), 0);
        EXPECT_TRUE(created);
    }

    // Fork and exit with _exit(0) so ~Upload() does not run, leaving the real
    // temp file behind just as a crash would.
    const pid_t pid = ::fork();
    ASSERT_NE(pid, -1);
    if (pid == 0) {
        FileStore childStore(dirPath_);
        Upload u;
        if (childStore.beginUpload("crashed.bin", 5, u) != 0) {
            ::_exit(1);
        }
        if (u.write("crash", 5) != 0) {
            ::_exit(2);
        }
        ::_exit(0);
    }

    int status = 0;
    ASSERT_EQ(::waitpid(pid, &status, 0), pid);
    ASSERT_TRUE(WIFEXITED(status));
    ASSERT_EQ(WEXITSTATUS(status), 0);

    // Confirm the stale temp file actually exists before constructing FileStore.
    const auto beforeEntries = listDirEntries(dirPath_);
    EXPECT_EQ(beforeEntries.size(), 2u);

    FileStore restarted(dirPath_);
    const auto afterEntries = listDirEntries(dirPath_);
    ASSERT_EQ(afterEntries.size(), 1u);
    EXPECT_EQ(afterEntries[0], "keep.txt");
}

// --- Upload, commit, read back, created flag, replace, remove ---

TEST_F(FileStoreTest, UploadCommitReadBackCreatedFlagAndReplace) {
    FileStore store(dirPath_);

    // Not visible before commit.
    Upload u1;
    ASSERT_EQ(store.beginUpload("hello.txt", 11, u1), 0);
    ASSERT_TRUE(static_cast<bool>(u1));
    ASSERT_EQ(u1.write("hello ", 6), 0);
    ASSERT_EQ(u1.write("world", 5), 0);

    OpenedFile preCommit;
    EXPECT_EQ(store.open("hello.txt", preCommit), ENOENT);

    bool created = false;
    ASSERT_EQ(u1.commit(created), 0);
    EXPECT_TRUE(created);

    OpenedFile opened1;
    ASSERT_EQ(store.open("hello.txt", opened1), 0);
    EXPECT_EQ(opened1.size, 11u);
    ASSERT_GE(opened1.etag.size(), 2u);
    EXPECT_EQ(opened1.etag.front(), '"');
    EXPECT_EQ(opened1.etag.back(), '"');
    EXPECT_EQ(readAllFd(opened1.fd.get()), "hello world");

    // Replace existing file -> created must be false.
    Upload u2;
    ASSERT_EQ(store.beginUpload("hello.txt", 3, u2), 0);
    ASSERT_EQ(u2.write("bye", 3), 0);
    bool created2 = true;
    ASSERT_EQ(u2.commit(created2), 0);
    EXPECT_FALSE(created2);

    OpenedFile opened2;
    ASSERT_EQ(store.open("hello.txt", opened2), 0);
    EXPECT_EQ(opened2.size, 3u);
    EXPECT_NE(opened2.etag, opened1.etag);
    EXPECT_EQ(readAllFd(opened2.fd.get()), "bye");

    // Remove and verify ENOENT afterwards.
    EXPECT_EQ(store.remove("hello.txt"), 0);
    OpenedFile afterRemove;
    EXPECT_EQ(store.open("hello.txt", afterRemove), ENOENT);
    EXPECT_EQ(store.remove("hello.txt"), ENOENT);
}

TEST_F(FileStoreTest, SupportsEmptyFileUploadAndRejectsImpossibleSize) {
    FileStore store(dirPath_);

    Upload empty;
    ASSERT_EQ(store.beginUpload("empty.bin", 0, empty), 0);
    bool created = false;
    ASSERT_EQ(empty.commit(created), 0);
    EXPECT_TRUE(created);

    OpenedFile opened;
    ASSERT_EQ(store.open("empty.bin", opened), 0);
    EXPECT_EQ(opened.size, 0u);
    EXPECT_EQ(readAllFd(opened.fd.get()), "");

    Upload tooBig;
    EXPECT_EQ(store.beginUpload("huge.bin", std::numeric_limits<std::uint64_t>::max(), tooBig), ENOSPC);
    EXPECT_FALSE(static_cast<bool>(tooBig));
}

TEST_F(FileStoreTest, AbandonedUploadLeavesNoFileOrTempFile) {
    FileStore store(dirPath_);

    {
        Upload abandoned;
        ASSERT_EQ(store.beginUpload("ghost.txt", 5, abandoned), 0);
        ASSERT_EQ(abandoned.write("abcde", 5), 0);
    }

    OpenedFile opened;
    EXPECT_EQ(store.open("ghost.txt", opened), ENOENT);
    EXPECT_TRUE(listDirEntries(dirPath_).empty());
}

// --- Moved Upload ---

TEST_F(FileStoreTest, MovedUploadTransfersOwnershipAndDiscardsReplacedTarget) {
    FileStore store(dirPath_);

    // Move construction.
    Upload u1;
    ASSERT_EQ(store.beginUpload("moved1.txt", 3, u1), 0);
    ASSERT_EQ(u1.write("ab", 2), 0);
    Upload u2(std::move(u1));
    EXPECT_FALSE(static_cast<bool>(u1));
    EXPECT_TRUE(static_cast<bool>(u2));
    ASSERT_EQ(u2.write("c", 1), 0);
    bool created1 = false;
    ASSERT_EQ(u2.commit(created1), 0);
    EXPECT_TRUE(created1);

    OpenedFile f1;
    ASSERT_EQ(store.open("moved1.txt", f1), 0);
    EXPECT_EQ(readAllFd(f1.fd.get()), "abc");

    // Move assignment over another active upload discards the overwritten target.
    Upload target;
    ASSERT_EQ(store.beginUpload("discarded.txt", 4, target), 0);
    ASSERT_EQ(target.write("temp", 4), 0);

    Upload src;
    ASSERT_EQ(store.beginUpload("moved2.txt", 2, src), 0);
    ASSERT_EQ(src.write("ok", 2), 0);

    target = std::move(src);
    EXPECT_FALSE(static_cast<bool>(src));
    EXPECT_TRUE(static_cast<bool>(target));

    bool created2 = false;
    ASSERT_EQ(target.commit(created2), 0);
    EXPECT_TRUE(created2);

    OpenedFile discarded;
    EXPECT_EQ(store.open("discarded.txt", discarded), ENOENT);
    OpenedFile f2;
    ASSERT_EQ(store.open("moved2.txt", f2), 0);
    EXPECT_EQ(readAllFd(f2.fd.get()), "ok");

    // Only moved1.txt and moved2.txt should exist (no leftover temp files).
    const auto entries = listDirEntries(dirPath_);
    EXPECT_EQ(entries.size(), 2u);
}

// --- Non-regular files: symlink, folder, FIFO ---

TEST_F(FileStoreTest, SymlinkFolderAndFifoReportEnoentWithoutBlocking) {
    FileStore store(dirPath_);

    // Target regular file for symlink.
    {
        Upload u;
        ASSERT_EQ(store.beginUpload("real.txt", 4, u), 0);
        ASSERT_EQ(u.write("data", 4), 0);
        bool created = false;
        ASSERT_EQ(u.commit(created), 0);
    }

    const std::string linkPath = dirPath_ + "/link.txt";
    ASSERT_EQ(::symlink("real.txt", linkPath.c_str()), 0);

    const std::string subDirPath = dirPath_ + "/subdir";
    ASSERT_EQ(::mkdir(subDirPath.c_str(), 0700), 0);

    const std::string fifoPath = dirPath_ + "/myfifo";
    ASSERT_EQ(::mkfifo(fifoPath.c_str(), 0600), 0);

    OpenedFile opened;
    EXPECT_EQ(store.open("link.txt", opened), ENOENT);
    EXPECT_EQ(store.open("subdir", opened), ENOENT);
    EXPECT_EQ(store.open("myfifo", opened), ENOENT);

    EXPECT_EQ(store.remove("link.txt"), ENOENT);
    EXPECT_EQ(store.remove("subdir"), ENOENT);
    EXPECT_EQ(store.remove("myfifo"), ENOENT);
}

// --- listJson ---

TEST_F(FileStoreTest, ListJsonIsSortedAndSkipsHiddenInvalidAndNonRegularEntries) {
    FileStore store(dirPath_);

    std::string emptyJson;
    ASSERT_EQ(store.listJson(emptyJson), 0);
    EXPECT_EQ(emptyJson, "[]");

    auto uploadFile = [&](const std::string& name, const std::string& content) {
        Upload u;
        ASSERT_EQ(store.beginUpload(name, content.size(), u), 0);
        if (!content.empty()) {
            ASSERT_EQ(u.write(content.data(), content.size()), 0);
        }
        bool created = false;
        ASSERT_EQ(u.commit(created), 0);
    };

    uploadFile("zebra.bin", "12345");
    uploadFile("alpha.txt", "hi");
    uploadFile("middle", "");

    // Entries that listJson must skip:
    {
        const UniqueFd hiddenFd(::open((dirPath_ + "/.hidden").c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0600));
        ASSERT_TRUE(static_cast<bool>(hiddenFd));
        const UniqueFd badNameFd(::open((dirPath_ + "/bad name.txt").c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0600));
        ASSERT_TRUE(static_cast<bool>(badNameFd));
    }

    ASSERT_EQ(::mkdir((dirPath_ + "/folder").c_str(), 0700), 0);
    ASSERT_EQ(::symlink("alpha.txt", (dirPath_ + "/sym.txt").c_str()), 0);
    ASSERT_EQ(::mkfifo((dirPath_ + "/fifo").c_str(), 0600), 0);

    std::string json;
    ASSERT_EQ(store.listJson(json), 0);
    EXPECT_EQ(json, R"([{"name":"alpha.txt","size":2},{"name":"middle","size":0},{"name":"zebra.bin","size":5}])");
}

}  // namespace
}  // namespace faststore
