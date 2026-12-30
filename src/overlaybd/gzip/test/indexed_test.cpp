/*
   Copyright The Overlaybd Authors

   Licensed under the Apache License, Version 2.0 (the "License");
   you may not use this file except in compliance with the License.
   You may obtain a copy of the License at

       http://www.apache.org/licenses/LICENSE-2.0

   Unless required by applicable law or agreed to in writing, software
   distributed under the License is distributed on an "AS IS" BASIS,
   WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
   See the License for the specific language governing permissions and
   limitations under the License.
*/

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <gtest/gtest.h>
#include <limits>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
#include <zlib.h>

#include <photon/common/alog.h>
#include <photon/fs/localfs.h>
#include <photon/fs/virtual-file.h>
#include <photon/photon.h>

#include "../../gzindex/gzfile.h"
#include "../../gzindex/gzfile_index.h"
#include "../gz.h"

namespace {

bool write_gzip_file(const std::string &path, const std::string &payload) {
    auto *writer = gzopen(path.c_str(), "wb");
    if (writer == nullptr)
        return false;
    if (!payload.empty()) {
        int written = gzwrite(writer, payload.data(), static_cast<unsigned int>(payload.size()));
        if (written != static_cast<int>(payload.size())) {
            gzclose(writer);
            return false;
        }
    }
    return gzclose(writer) == Z_OK;
}

bool read_all_bytes(const std::string &path, std::string &out) {
    auto *fs = photon::fs::new_localfs_adaptor();
    if (fs == nullptr)
        return false;
    DEFER(delete fs);
    auto *f = fs->open(path.c_str(), O_RDONLY, 0644);
    if (f == nullptr)
        return false;
    DEFER(delete f);
    struct stat st{};
    if (f->fstat(&st) != 0)
        return false;
    out.resize(static_cast<size_t>(st.st_size));
    if (st.st_size == 0)
        return true;
    return f->pread(&out[0], out.size(), 0) == static_cast<ssize_t>(out.size());
}

bool write_all_bytes(const std::string &path, const std::string &data) {
    auto *fs = photon::fs::new_localfs_adaptor();
    if (fs == nullptr)
        return false;
    DEFER(delete fs);
    auto *f = fs->open(path.c_str(), O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (f == nullptr)
        return false;
    DEFER(delete f);
    if (data.empty())
        return true;
    return f->pwrite(data.data(), data.size(), 0) == static_cast<ssize_t>(data.size());
}


std::string find_staging_file(const std::string &dir) {
    DIR *dp = ::opendir(dir.c_str());
    if (dp == nullptr)
        return "";
    std::string found;
    while (auto *ent = ::readdir(dp)) {
        if (std::strncmp(ent->d_name, ".gzindex.", 9) == 0) {
            found = dir + "/" + ent->d_name;
            break;
        }
    }
    ::closedir(dp);
    return found;
}

class FailingStatFile final : public photon::fs::VirtualReadOnlyFile {
public:
    photon::fs::IFileSystem *filesystem() override {
        return nullptr;
    }
    int fstat(struct stat *) override {
        errno = EBADF;
        return -1;
    }
    ssize_t read(void *, size_t) override {
        errno = EIO;
        return -1;
    }
};

class IndexedGzTest : public ::testing::Test {
protected:
    void SetUp() override {
        char tmpl[] = "/tmp/overlaybd-indexed-gzip-XXXXXX";
        ASSERT_NE(mkdtemp(tmpl), nullptr);
        dir_ = tmpl;
        fs_ = photon::fs::new_localfs_adaptor();
        ASSERT_NE(fs_, nullptr);

        // Deterministic mixed-entropy 4 MiB payload that compresses well above
        // WINSIZE (32 KiB) across multiple DEFLATE blocks and 1 MiB checkpoints.
        constexpr size_t kPayloadSize = 4U << 20;
        payload_.resize(kPayloadSize);
        uint64_t state = 0x9e3779b97f4a7c15ULL;
        for (size_t i = 0; i < kPayloadSize; ++i) {
            if ((i & 0x3fU) < 32U) {
                state ^= state << 13;
                state ^= state >> 7;
                state ^= state << 17;
                payload_[i] = static_cast<char>(state & 0xffU);
            } else {
                payload_[i] = static_cast<char>('a' + ((i * 7 + (i >> 10)) % 26));
            }
        }

        gzip_path_ = dir_ + "/layer.tar.gz";
        ref_index_path_ = dir_ + "/ref.gzip.meta";
        index_path_ = dir_ + "/single.gzip.meta";
        ASSERT_TRUE(write_gzip_file(gzip_path_, payload_));

        auto *ref_src = fs_->open(gzip_path_.c_str(), O_RDONLY, 0644);
        ASSERT_NE(ref_src, nullptr);
        DEFER(delete ref_src);
        struct stat gz_st{};
        ASSERT_EQ(ref_src->fstat(&gz_st), 0);
        ASSERT_GT(gz_st.st_size, static_cast<off_t>(WINSIZE * 4));
        ASSERT_EQ(create_gz_index(ref_src, ref_index_path_.c_str(), 1 << 20), 0);
        ASSERT_TRUE(read_all_bytes(ref_index_path_, ref_index_bytes_));
        ASSERT_GE(ref_index_bytes_.size(), sizeof(IndexFileHeader));
        IndexFileHeader ref_header{};
        std::memcpy(&ref_header, ref_index_bytes_.data(), sizeof(ref_header));
        ASSERT_GE(ref_header.index_num, 3);
    }

    void TearDown() override {
        delete fs_;
        fs_ = nullptr;
        for (const auto &p : extra_files_)
            (void)::unlink(p.c_str());
        (void)::unlink(gzip_path_.c_str());
        (void)::unlink(ref_index_path_.c_str());
        (void)::unlink(index_path_.c_str());
        (void)::rmdir(dir_.c_str());
    }

    std::string temp_file(const std::string &name) {
        std::string p = dir_ + "/" + name;
        extra_files_.push_back(p);
        return p;
    }

    std::string dir_;
    std::string gzip_path_;
    std::string ref_index_path_;
    std::string index_path_;
    std::string payload_;
    std::string ref_index_bytes_;
    std::vector<std::string> extra_files_;
    photon::fs::IFileSystem *fs_ = nullptr;
};

TEST_F(IndexedGzTest, MatchesCreateGzIndexByteForByteAndPread) {
    auto *source = fs_->open(gzip_path_.c_str(), O_RDONLY, 0644);
    ASSERT_NE(source, nullptr);
    DEFER(delete source);

    auto *indexed = open_indexed_gzfile_adaptor(source, index_path_.c_str(), 1 << 20);
    ASSERT_NE(indexed, nullptr);
    {
        DEFER(delete indexed);
        std::string actual;
        actual.reserve(payload_.size());
        std::vector<char> buf(8192);
        for (;;) {
            auto n = indexed->read(buf.data(), buf.size());
            ASSERT_GE(n, 0);
            if (n == 0)
                break;
            actual.append(buf.data(), static_cast<size_t>(n));
        }
        EXPECT_EQ(actual, payload_);
        auto *finalizer = dynamic_cast<IIndexedGzFile *>(indexed);
        ASSERT_NE(finalizer, nullptr);
        ASSERT_EQ(finalizer->finalize_index(), 0);
        // Finalization must be idempotent.
        ASSERT_EQ(finalizer->finalize_index(), 0);
    }

    std::string actual_index;
    ASSERT_TRUE(read_all_bytes(index_path_, actual_index));
    EXPECT_EQ(actual_index, ref_index_bytes_);

    // Verify random pread via runtime GzFile using the produced index.
    auto *gz_data = fs_->open(gzip_path_.c_str(), O_RDONLY, 0644);
    auto *gz_idx = fs_->open(index_path_.c_str(), O_RDONLY, 0644);
    ASSERT_NE(gz_data, nullptr);
    ASSERT_NE(gz_idx, nullptr);
    auto *gz = new_gzfile(gz_data, gz_idx, true);
    ASSERT_NE(gz, nullptr);
    DEFER(delete gz);

    const off_t offsets[] = {0, 512, (1 << 20) + 123, (2 << 20) + 4096,
                             (3 << 20) + 777, static_cast<off_t>(payload_.size() - 4096)};
    for (off_t off : offsets) {
        std::string buf(4096, '\0');
        ASSERT_EQ(gz->pread(&buf[0], buf.size(), off), static_cast<ssize_t>(buf.size()));
        EXPECT_EQ(buf, payload_.substr(static_cast<size_t>(off), buf.size()));
    }
}

TEST_F(IndexedGzTest, ForwardSeekMatchesCreateGzIndexByteForByte) {
    auto *source = fs_->open(gzip_path_.c_str(), O_RDONLY, 0644);
    ASSERT_NE(source, nullptr);
    DEFER(delete source);

    auto *indexed = open_indexed_gzfile_adaptor(source, index_path_.c_str(), 1 << 20);
    ASSERT_NE(indexed, nullptr);
    {
        DEFER(delete indexed);
        std::string head(512, '\0');
        ASSERT_EQ(indexed->read(&head[0], head.size()), 512);
        EXPECT_EQ(head, payload_.substr(0, 512));
        EXPECT_EQ(indexed->lseek(0, SEEK_CUR), 512);

        // Skip across multiple checkpoints via SEEK_CUR (UnTar meta_only pattern).
        const off_t skip1 = (1 << 20) + 1536;
        EXPECT_EQ(indexed->lseek(skip1, SEEK_CUR), 512 + skip1);

        std::string mid(1024, '\0');
        ASSERT_EQ(indexed->read(&mid[0], mid.size()), 1024);
        EXPECT_EQ(mid, payload_.substr(static_cast<size_t>(512 + skip1), 1024));

        // Forward SEEK_SET to an offset beyond the second checkpoint.
        const off_t target = (2 << 20) + 8192;
        EXPECT_EQ(indexed->lseek(target, SEEK_SET), target);

        std::string tail(2048, '\0');
        ASSERT_EQ(indexed->read(&tail[0], tail.size()), 2048);
        EXPECT_EQ(tail, payload_.substr(static_cast<size_t>(target), 2048));

        // Stop early before EOF (like UnTar stopping at zero tar blocks) and finalize.
        auto *finalizer = dynamic_cast<IIndexedGzFile *>(indexed);
        ASSERT_NE(finalizer, nullptr);
        ASSERT_EQ(finalizer->finalize_index(), 0);
    }

    std::string actual_index;
    ASSERT_TRUE(read_all_bytes(index_path_, actual_index));
    EXPECT_EQ(actual_index, ref_index_bytes_);
}

TEST_F(IndexedGzTest, RejectsInvalidSpanAndSeek) {
    auto *source = fs_->open(gzip_path_.c_str(), O_RDONLY, 0644);
    ASSERT_NE(source, nullptr);
    DEFER(delete source);

    errno = 0;
    EXPECT_EQ(open_indexed_gzfile_adaptor(source, index_path_.c_str(), 1024), nullptr);
    EXPECT_EQ(errno, EINVAL);

    errno = 0;
    EXPECT_EQ(open_indexed_gzfile_adaptor(
                  source, index_path_.c_str(),
                  static_cast<off_t>(std::numeric_limits<int32_t>::max()) + 1),
              nullptr);
    EXPECT_EQ(errno, EINVAL);

    errno = 0;
    EXPECT_EQ(open_indexed_gzfile_adaptor(source, index_path_.c_str(), static_cast<off_t>(1LL << 32)),
              nullptr);
    EXPECT_EQ(errno, EINVAL);
    EXPECT_NE(::access(index_path_.c_str(), F_OK), 0);

    auto *indexed = open_indexed_gzfile_adaptor(source, index_path_.c_str(), 1 << 20);
    ASSERT_NE(indexed, nullptr);
    DEFER(delete indexed);

    char buf[256];
    ASSERT_EQ(indexed->read(buf, sizeof(buf)), static_cast<ssize_t>(sizeof(buf)));

    errno = 0;
    EXPECT_EQ(indexed->lseek(-1, SEEK_CUR), -1);
    EXPECT_EQ(errno, ESPIPE);

    errno = 0;
    EXPECT_EQ(indexed->lseek(0, SEEK_SET), -1);
    EXPECT_EQ(errno, ESPIPE);

    errno = 0;
    EXPECT_EQ(indexed->lseek(0, SEEK_END), -1);
    EXPECT_EQ(errno, ESPIPE);
}

TEST_F(IndexedGzTest, PreservesUntouchedIndexAndErrnoOnInitFailure) {
    // 1. Source fstat failure must not unlink a pre-existing index file and must preserve errno.
    const std::string existing = temp_file("untouched.gzip.meta");
    ASSERT_TRUE(write_all_bytes(existing, "keep-me"));
    FailingStatFile bad_source;
    errno = 0;
    EXPECT_EQ(open_indexed_gzfile_adaptor(&bad_source, existing.c_str(), 1 << 20), nullptr);
    EXPECT_EQ(errno, EBADF);
    std::string contents;
    ASSERT_TRUE(read_all_bytes(existing, contents));
    EXPECT_EQ(contents, "keep-me");

    // 2. Failing to open the index path (e.g., EISDIR or EACCES) must preserve the target and errno.
    auto *source = fs_->open(gzip_path_.c_str(), O_RDONLY, 0644);
    ASSERT_NE(source, nullptr);
    DEFER(delete source);

    const std::string dir_target = dir_ + "/existing-dir";
    ASSERT_EQ(::mkdir(dir_target.c_str(), 0755), 0);
    DEFER((void)::rmdir(dir_target.c_str()));
    errno = 0;
    EXPECT_EQ(open_indexed_gzfile_adaptor(source, dir_target.c_str(), 1 << 20), nullptr);
    EXPECT_EQ(errno, EISDIR);
    struct stat st{};
    ASSERT_EQ(::stat(dir_target.c_str(), &st), 0);
    EXPECT_TRUE(S_ISDIR(st.st_mode));

    if (::geteuid() != 0) {
        const std::string ro_target = temp_file("readonly.gzip.meta");
        ASSERT_TRUE(write_all_bytes(ro_target, "readonly-data"));
        ASSERT_EQ(::chmod(ro_target.c_str(), 0444), 0);
        DEFER((void)::chmod(ro_target.c_str(), 0644));
        errno = 0;
        EXPECT_EQ(open_indexed_gzfile_adaptor(source, ro_target.c_str(), 1 << 20), nullptr);
        EXPECT_EQ(errno, EACCES);
        std::string ro_contents;
        ASSERT_TRUE(read_all_bytes(ro_target, ro_contents));
        EXPECT_EQ(ro_contents, "readonly-data");
    }
}

TEST_F(IndexedGzTest, UnfinalizedDestructorUnlinksPartialIndex) {
    auto *source = fs_->open(gzip_path_.c_str(), O_RDONLY, 0644);
    ASSERT_NE(source, nullptr);
    DEFER(delete source);

    auto *indexed = open_indexed_gzfile_adaptor(source, index_path_.c_str(), 1 << 20);
    ASSERT_NE(indexed, nullptr);
    char buf[4096];
    ASSERT_EQ(indexed->read(buf, sizeof(buf)), static_cast<ssize_t>(sizeof(buf)));
    delete indexed;

    EXPECT_NE(::access(index_path_.c_str(), F_OK), 0);
}

TEST_F(IndexedGzTest, UnfinalizedSymlinkCleanupPreservesLinkAndRemovesTarget) {
    auto *source = fs_->open(gzip_path_.c_str(), O_RDONLY, 0644);
    ASSERT_NE(source, nullptr);
    DEFER(delete source);

    const std::string target_path = temp_file("real.gzip.meta");
    const std::string link_path = temp_file("link.gzip.meta");
    ASSERT_EQ(::symlink("real.gzip.meta", link_path.c_str()), 0);

    auto *indexed = open_indexed_gzfile_adaptor(source, link_path.c_str(), 1 << 20);
    ASSERT_NE(indexed, nullptr);
    // Target must not be created until finalize_index() atomically publishes it.
    EXPECT_NE(::access(target_path.c_str(), F_OK), 0);
    char buf[4096];
    ASSERT_EQ(indexed->read(buf, sizeof(buf)), static_cast<ssize_t>(sizeof(buf)));
    delete indexed;

    EXPECT_NE(::access(target_path.c_str(), F_OK), 0);
    struct stat st{};
    ASSERT_EQ(::lstat(link_path.c_str(), &st), 0);
    EXPECT_TRUE(S_ISLNK(st.st_mode));
}

TEST_F(IndexedGzTest, PreservesExistingIndexAndHardLinkOnFailedReindex) {
    const std::string hardlink_path = temp_file("hardlink.gzip.meta");
    ASSERT_TRUE(write_all_bytes(index_path_, "valid-existing-index"));
    ASSERT_EQ(::link(index_path_.c_str(), hardlink_path.c_str()), 0);

    // 1. Mid-stream failure (corrupted CRC) must leave existing index untouched.
    std::string raw;
    ASSERT_TRUE(read_all_bytes(gzip_path_, raw));
    ASSERT_GT(raw.size(), 16U);
    raw[raw.size() - 6] ^= 0x5a;
    const std::string bad_crc = temp_file("bad_crc_preserve.gz");
    ASSERT_TRUE(write_all_bytes(bad_crc, raw));

    {
        auto *source = fs_->open(bad_crc.c_str(), O_RDONLY, 0644);
        ASSERT_NE(source, nullptr);
        DEFER(delete source);
        auto *indexed = open_indexed_gzfile_adaptor(source, index_path_.c_str(), 1 << 20);
        ASSERT_NE(indexed, nullptr);
        DEFER(delete indexed);
        auto *finalizer = dynamic_cast<IIndexedGzFile *>(indexed);
        ASSERT_NE(finalizer, nullptr);
        EXPECT_EQ(finalizer->finalize_index(), -1);
    }

    std::string preserved;
    ASSERT_TRUE(read_all_bytes(index_path_, preserved));
    EXPECT_EQ(preserved, "valid-existing-index");
    std::string hardlink_contents;
    ASSERT_TRUE(read_all_bytes(hardlink_path, hardlink_contents));
    EXPECT_EQ(hardlink_contents, "valid-existing-index");

    // 2. Successful re-index atomically replaces index_path_ without mutating hardlink_path.
    {
        auto *source = fs_->open(gzip_path_.c_str(), O_RDONLY, 0644);
        ASSERT_NE(source, nullptr);
        DEFER(delete source);
        auto *indexed = open_indexed_gzfile_adaptor(source, index_path_.c_str(), 1 << 20);
        ASSERT_NE(indexed, nullptr);
        DEFER(delete indexed);
        auto *finalizer = dynamic_cast<IIndexedGzFile *>(indexed);
        ASSERT_NE(finalizer, nullptr);
        ASSERT_EQ(finalizer->finalize_index(), 0);
    }

    std::string updated;
    ASSERT_TRUE(read_all_bytes(index_path_, updated));
    EXPECT_EQ(updated, ref_index_bytes_);
    ASSERT_TRUE(read_all_bytes(hardlink_path, hardlink_contents));
    EXPECT_EQ(hardlink_contents, "valid-existing-index");
}

TEST_F(IndexedGzTest, OpenGzfileAdaptorFromIFileReadsPayload) {
    auto *source = fs_->open(gzip_path_.c_str(), O_RDONLY, 0644);
    ASSERT_NE(source, nullptr);
    DEFER(delete source);

    auto *gz = open_gzfile_adaptor(source);
    ASSERT_NE(gz, nullptr);
    DEFER(delete gz);

    std::string decoded;
    decoded.reserve(payload_.size());
    std::vector<char> buf(65536);
    for (;;) {
        ssize_t n = gz->read(buf.data(), buf.size());
        ASSERT_GE(n, 0);
        if (n == 0)
            break;
        decoded.append(buf.data(), static_cast<size_t>(n));
    }
    EXPECT_EQ(decoded, payload_);
}

TEST_F(IndexedGzTest, RejectsTruncatedGzipAndCleansUpIndex) {
    std::string raw;
    ASSERT_TRUE(read_all_bytes(gzip_path_, raw));
    ASSERT_GT(raw.size(), 32U);
    raw.resize(raw.size() - 16);

    const std::string truncated = temp_file("truncated.gz");
    ASSERT_TRUE(write_all_bytes(truncated, raw));

    auto *source = fs_->open(truncated.c_str(), O_RDONLY, 0644);
    ASSERT_NE(source, nullptr);
    DEFER(delete source);

    auto *indexed = open_indexed_gzfile_adaptor(source, index_path_.c_str(), 1 << 20);
    ASSERT_NE(indexed, nullptr);
    {
        DEFER(delete indexed);
        std::vector<char> buf(16384);
        ssize_t n = 0;
        do {
            n = indexed->read(buf.data(), buf.size());
        } while (n > 0);
        EXPECT_EQ(n, -1);
        // Once in error state, subsequent reads and finalization must fail immediately.
        EXPECT_EQ(indexed->read(buf.data(), buf.size()), -1);
        auto *finalizer = dynamic_cast<IIndexedGzFile *>(indexed);
        ASSERT_NE(finalizer, nullptr);
        EXPECT_EQ(finalizer->finalize_index(), -1);
    }
    EXPECT_NE(::access(index_path_.c_str(), F_OK), 0);
}

TEST_F(IndexedGzTest, RejectsCorruptedCrcAndCleansUpIndex) {
    std::string raw;
    ASSERT_TRUE(read_all_bytes(gzip_path_, raw));
    ASSERT_GT(raw.size(), 16U);
    raw[raw.size() - 6] ^= 0x5a;

    const std::string bad_crc = temp_file("bad_crc.gz");
    ASSERT_TRUE(write_all_bytes(bad_crc, raw));

    auto *source = fs_->open(bad_crc.c_str(), O_RDONLY, 0644);
    ASSERT_NE(source, nullptr);
    DEFER(delete source);

    auto *indexed = open_indexed_gzfile_adaptor(source, index_path_.c_str(), 1 << 20);
    ASSERT_NE(indexed, nullptr);
    {
        DEFER(delete indexed);
        auto *finalizer = dynamic_cast<IIndexedGzFile *>(indexed);
        ASSERT_NE(finalizer, nullptr);
        EXPECT_EQ(finalizer->finalize_index(), -1);
    }
    EXPECT_NE(::access(index_path_.c_str(), F_OK), 0);
}

TEST_F(IndexedGzTest, RejectsMultiMemberGzip) {
    const std::string part1 = temp_file("part1.gz");
    const std::string part2 = temp_file("part2.gz");
    const std::string multi = temp_file("multi.gz");
    ASSERT_TRUE(write_gzip_file(part1, std::string(4096, 'x')));
    ASSERT_TRUE(write_gzip_file(part2, std::string(4096, 'y')));

    std::string b1, b2;
    ASSERT_TRUE(read_all_bytes(part1, b1));
    ASSERT_TRUE(read_all_bytes(part2, b2));
    ASSERT_TRUE(write_all_bytes(multi, b1 + b2));

    auto *source = fs_->open(multi.c_str(), O_RDONLY, 0644);
    ASSERT_NE(source, nullptr);
    DEFER(delete source);

    auto *indexed = open_indexed_gzfile_adaptor(source, index_path_.c_str(), 1 << 20);
    ASSERT_NE(indexed, nullptr);
    {
        DEFER(delete indexed);
        std::vector<char> buf(8192);
        errno = 0;
        EXPECT_EQ(indexed->read(buf.data(), buf.size()), -1);
        EXPECT_EQ(errno, EINVAL);
        auto *finalizer = dynamic_cast<IIndexedGzFile *>(indexed);
        ASSERT_NE(finalizer, nullptr);
        EXPECT_EQ(finalizer->finalize_index(), -1);
    }
    EXPECT_NE(::access(index_path_.c_str(), F_OK), 0);
}

TEST_F(IndexedGzTest, EmptyGzipMatchesCreateGzIndex) {
    const std::string empty_gz = temp_file("empty.gz");
    const std::string empty_ref = temp_file("empty.ref.meta");
    ASSERT_TRUE(write_gzip_file(empty_gz, ""));

    {
        auto *ref_src = fs_->open(empty_gz.c_str(), O_RDONLY, 0644);
        ASSERT_NE(ref_src, nullptr);
        DEFER(delete ref_src);
        ASSERT_EQ(create_gz_index(ref_src, empty_ref.c_str(), 1 << 20), 0);
    }

    auto *source = fs_->open(empty_gz.c_str(), O_RDONLY, 0644);
    ASSERT_NE(source, nullptr);
    DEFER(delete source);

    auto *indexed = open_indexed_gzfile_adaptor(source, index_path_.c_str(), 1 << 20);
    ASSERT_NE(indexed, nullptr);
    {
        DEFER(delete indexed);
        char buf[64];
        EXPECT_EQ(indexed->read(buf, sizeof(buf)), 0);
        auto *finalizer = dynamic_cast<IIndexedGzFile *>(indexed);
        ASSERT_NE(finalizer, nullptr);
        ASSERT_EQ(finalizer->finalize_index(), 0);
    }

    std::string ref_bytes, actual_bytes;
    ASSERT_TRUE(read_all_bytes(empty_ref, ref_bytes));
    ASSERT_TRUE(read_all_bytes(index_path_, actual_bytes));
    EXPECT_EQ(actual_bytes, ref_bytes);
}


TEST_F(IndexedGzTest, RejectsNonRegularIndexTargets) {
    const std::string fifo = temp_file("target.fifo");
    ASSERT_EQ(::mkfifo(fifo.c_str(), 0600), 0);
    for (const auto &target : {fifo, std::string("/dev/null")}) {
        auto *source = fs_->open(gzip_path_.c_str(), O_RDONLY, 0644);
        ASSERT_NE(source, nullptr);
        errno = 0;
        auto *indexed = open_indexed_gzfile_adaptor(source, target.c_str(), 1 << 20);
        EXPECT_EQ(indexed, nullptr);
        EXPECT_EQ(errno, EINVAL);
        delete indexed;
        delete source;
        EXPECT_TRUE(find_staging_file(dir_).empty());
    }
    struct stat st{};
    ASSERT_EQ(::lstat(fifo.c_str(), &st), 0);
    EXPECT_TRUE(S_ISFIFO(st.st_mode));
}

TEST_F(IndexedGzTest, KeepsStagingFilePrivateAndHonorsUmask) {
    auto run = [&](mode_t mask, mode_t expected) {
        mode_t old = ::umask(mask);
        DEFER(::umask(old));
        const std::string target = temp_file("umask-" + std::to_string(mask) + ".meta");
        auto *source = fs_->open(gzip_path_.c_str(), O_RDONLY, 0644);
        ASSERT_NE(source, nullptr);
        DEFER(delete source);
        auto *indexed = open_indexed_gzfile_adaptor(source, target.c_str(), 1 << 20);
        ASSERT_NE(indexed, nullptr);
        {
            DEFER(delete indexed);
            auto staging = find_staging_file(dir_);
            ASSERT_FALSE(staging.empty());
            struct stat st{};
            ASSERT_EQ(::stat(staging.c_str(), &st), 0);
            EXPECT_EQ(st.st_mode & 0777, static_cast<mode_t>(0600));
            auto *finalizer = dynamic_cast<IIndexedGzFile *>(indexed);
            ASSERT_NE(finalizer, nullptr);
            ASSERT_EQ(finalizer->finalize_index(), 0);
        }
        struct stat st{};
        ASSERT_EQ(::stat(target.c_str(), &st), 0);
        EXPECT_EQ(st.st_mode & 0777, expected);
    };
    run(0022, 0644);
    run(0077, 0600);
    run(0027, 0640);
}

TEST_F(IndexedGzTest, PreservesExistingIndexPermissionsOnReplace) {
    for (mode_t mode : {static_cast<mode_t>(0600), static_cast<mode_t>(0640)}) {
        const std::string target = temp_file("existing-" + std::to_string(mode) + ".meta");
        ASSERT_TRUE(write_all_bytes(target, "old"));
        ASSERT_EQ(::chmod(target.c_str(), mode), 0);
        mode_t old = ::umask(0022);
        DEFER(::umask(old));
        auto *source = fs_->open(gzip_path_.c_str(), O_RDONLY, 0644);
        ASSERT_NE(source, nullptr);
        DEFER(delete source);
        auto *indexed = open_indexed_gzfile_adaptor(source, target.c_str(), 1 << 20);
        ASSERT_NE(indexed, nullptr);
        {
            DEFER(delete indexed);
            auto *finalizer = dynamic_cast<IIndexedGzFile *>(indexed);
            ASSERT_NE(finalizer, nullptr);
            ASSERT_EQ(finalizer->finalize_index(), 0);
        }
        struct stat st{};
        ASSERT_EQ(::stat(target.c_str(), &st), 0);
        EXPECT_EQ(st.st_mode & 0777, mode);
        std::string actual;
        ASSERT_TRUE(read_all_bytes(target, actual));
        EXPECT_EQ(actual, ref_index_bytes_);
    }
}


} // namespace

int main(int argc, char **argv) {
    set_log_output_level(1);
    ::testing::InitGoogleTest(&argc, argv);
    if (photon::init(photon::INIT_EVENT_DEFAULT, photon::INIT_IO_DEFAULT) != 0)
        return 1;
    int ret = RUN_ALL_TESTS();
    photon::fini();
    return ret;
}
