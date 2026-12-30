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

#include "gz.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <limits.h>
#include <limits>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>
#include <zlib.h>

#include <photon/common/alog.h>
#include <photon/fs/filesystem.h>
#include <photon/fs/localfs.h>
#include <photon/fs/virtual-file.h>

#include "../gzindex/gzfile_index.h"

bool resolve_index_path(const std::string &path, std::string &target_out, int &err_out) {
    constexpr int kMaxSymlinkDepth = 40;
    std::string cur = path;
    for (int depth = 0; depth < kMaxSymlinkDepth; ++depth) {
        if (cur.empty()) {
            err_out = ENOENT;
            return false;
        }
        if (cur.back() == '/') {
            struct stat st{};
            if (::stat(cur.c_str(), &st) == 0)
                err_out = S_ISDIR(st.st_mode) ? EISDIR : ENOTDIR;
            else
                err_out = errno == 0 ? ENOENT : errno;
            return false;
        }
        auto slash = cur.rfind('/');
        std::string dir = (slash == std::string::npos)
                              ? "."
                              : (slash == 0 ? "/" : cur.substr(0, slash));
        std::string base = (slash == std::string::npos) ? cur : cur.substr(slash + 1);
        if (base.empty()) {
            err_out = ENOENT;
            return false;
        }
        if (base == "." || base == "..") {
            err_out = EISDIR;
            return false;
        }
        char resolved_dir[PATH_MAX];
        if (::realpath(dir.c_str(), resolved_dir) == nullptr) {
            err_out = errno == 0 ? ENOENT : errno;
            return false;
        }
        std::string parent(resolved_dir);
        std::string candidate = (parent == "/") ? ("/" + base) : (parent + "/" + base);
        struct stat st{};
        if (::lstat(candidate.c_str(), &st) != 0) {
            if (errno == ENOENT) {
                target_out = std::move(candidate);
                return true;
            }
            err_out = errno == 0 ? EIO : errno;
            return false;
        }
        if (!S_ISLNK(st.st_mode)) {
            target_out = std::move(candidate);
            return true;
        }
        char link_buf[PATH_MAX];
        ssize_t len = ::readlink(candidate.c_str(), link_buf, sizeof(link_buf));
        if (len < 0) {
            err_out = errno == 0 ? EIO : errno;
            return false;
        }
        if (len == 0) {
            err_out = ENOENT;
            return false;
        }
        if (static_cast<size_t>(len) >= sizeof(link_buf)) {
            err_out = ENAMETOOLONG;
            return false;
        }
        std::string link_target(link_buf, static_cast<size_t>(len));
        cur = link_target[0] == '/' ? std::move(link_target)
                                    : ((parent == "/") ? ("/" + link_target)
                                                        : (parent + "/" + link_target));
    }
    err_out = ELOOP;
    return false;
}


namespace {

using photon::fs::IFile;
using photon::fs::VirtualReadOnlyFile;

mode_t process_umask() {
    FILE *file = ::fopen("/proc/self/status", "r");
    if (file != nullptr) {
        char line[256];
        while (::fgets(line, sizeof(line), file) != nullptr) {
            if (std::strncmp(line, "Umask:", 6) == 0) {
                char *end = nullptr;
                unsigned long value = std::strtoul(line + 6, &end, 8);
                if (end != line + 6) {
                    ::fclose(file);
                    return static_cast<mode_t>(value & 0777);
                }
                break;
            }
        }
        ::fclose(file);
    }
    return 0077;
}

class IndexedGzFile final : public VirtualReadOnlyFile, public IIndexedGzFile {
public:
    IndexedGzFile(IFile *source, const char *index_path, off_t span, bool build_index = true)
        : source_(source),
          index_path_(index_path == nullptr ? "" : index_path),
          span_(span),
          build_index_(build_index) {
        if (source_ == nullptr) {
            error_ = EINVAL;
            return;
        }
        struct stat st{};
        if (source_->fstat(&st) != 0) {
            error_ = errno == 0 ? EIO : errno;
            return;
        }
        if (st.st_size < 0) {
            error_ = EINVAL;
            return;
        }
        compressed_size_ = st.st_size;
        if (build_index_ &&
            init_index_header(source_, index_header_, span_, GZ_DICT_COMPERSS_ALGO,
                              GZ_COMPRESS_LEVEL) != 0) {
            error_ = errno == 0 ? EIO : errno;
            return;
        }
        std::memset(&stream_, 0, sizeof(stream_));
        if (inflateInit2(&stream_, 47) != Z_OK) {
            error_ = EIO;
            return;
        }
        inflate_initialized_ = true;
        if (build_index_) {
            int resolve_err = 0;
            if (!resolve_index_path(index_path_, target_path_, resolve_err)) {
                error_ = resolve_err == 0 ? EIO : resolve_err;
                return;
            }
            struct stat target_st{};
            if (::lstat(target_path_.c_str(), &target_st) == 0) {
                if (S_ISDIR(target_st.st_mode)) {
                    error_ = EISDIR;
                    return;
                }
                if (!S_ISREG(target_st.st_mode)) {
                    error_ = EINVAL;
                    return;
                }
                if (::access(target_path_.c_str(), W_OK) != 0) {
                    error_ = errno == 0 ? EACCES : errno;
                    return;
                }
                existed_ = true;
                existing_mode_ = target_st.st_mode & 0777;
            } else if (errno != ENOENT) {
                error_ = errno == 0 ? EIO : errno;
                return;
            }
            auto slash = target_path_.rfind('/');
            std::string parent_dir = slash == std::string::npos
                                         ? "."
                                         : (slash == 0 ? "/" : target_path_.substr(0, slash));
            std::string tmpl = (parent_dir == "/") ? "/.gzindex.XXXXXX"
                                                   : (parent_dir + "/.gzindex.XXXXXX");
            std::vector<char> tmpl_buf(tmpl.begin(), tmpl.end());
            tmpl_buf.push_back('\0');
            int tmp_fd = ::mkstemp(tmpl_buf.data());
            if (tmp_fd < 0) {
                error_ = errno == 0 ? EIO : errno;
                return;
            }
            tmp_path_ = tmpl_buf.data();
            index_file_ = photon::fs::new_localfile_adaptor(tmp_fd);
            if (index_file_ == nullptr) {
                error_ = errno == 0 ? ENOMEM : errno;
                (void)::close(tmp_fd);
                return;
            }
            index_filter_ = new_index_filter(&index_header_, &indexes_, index_file_);
            if (index_filter_ == nullptr) {
                error_ = ENOMEM;
                return;
            }
        }
        ready_ = true;
    }

    ~IndexedGzFile() override {
        int saved_errno = errno;
        if (inflate_initialized_)
            (void)inflateEnd(&stream_);
        delete_index_filter(index_filter_);
        for (auto *entry : indexes_)
            delete entry;
        delete index_file_;
        if (!index_finalized_ && !tmp_path_.empty())
            (void)::unlink(tmp_path_.c_str());
        errno = saved_errno;
    }

    bool ready() const {
        return ready_;
    }

    int error() const {
        return error_;
    }

    photon::fs::IFileSystem *filesystem() override {
        return nullptr;
    }

    int fstat(struct stat *buf) override {
        if (buf == nullptr) {
            errno = EINVAL;
            return -1;
        }
        std::memset(buf, 0, sizeof(*buf));
        buf->st_size = compressed_size_;
        return 0;
    }

    off_t lseek(off_t offset, int whence) override {
        if (!ready_ || error_ != 0) {
            errno = error_ == 0 ? EIO : error_;
            return -1;
        }
        off_t skip = 0;
        if (whence == SEEK_CUR && offset >= 0) {
            skip = offset;
        } else if (whence == SEEK_SET && offset >= current_offset_) {
            skip = offset - current_offset_;
        } else {
            errno = ESPIPE;
            return -1;
        }

        while (skip > 0) {
            auto available = buffered_end_ - buffered_offset_;
            if (available != 0) {
                auto n = static_cast<size_t>(std::min<off_t>(skip, static_cast<off_t>(available)));
                buffered_offset_ += n;
                current_offset_ += static_cast<off_t>(n);
                skip -= static_cast<off_t>(n);
                continue;
            }
            if (stream_end_) {
                return fail(EIO);
            }
            if (step_inflate() != 0) {
                return -1;
            }
        }
        return current_offset_;
    }

    ssize_t read(void *buf, size_t count) override {
        if (!ready_ || error_ != 0) {
            errno = error_ == 0 ? EIO : error_;
            return -1;
        }
        if (buf == nullptr && count != 0) {
            errno = EINVAL;
            return -1;
        }

        auto *dst = static_cast<unsigned char *>(buf);
        size_t copied = 0;
        while (copied < count) {
            auto available = buffered_end_ - buffered_offset_;
            if (available != 0) {
                auto n = std::min(available, count - copied);
                std::memcpy(dst + copied, output_.data() + buffered_offset_, n);
                buffered_offset_ += n;
                copied += n;
                continue;
            }
            if (stream_end_)
                break;
            if (step_inflate() != 0)
                return -1;
        }
        current_offset_ += static_cast<off_t>(copied);
        return static_cast<ssize_t>(copied);
    }

    int finalize_index() override {
        if (!build_index_ || index_finalized_)
            return 0;
        if (!ready_ || error_ != 0) {
            errno = error_ == 0 ? EIO : error_;
            return -1;
        }
        while (!stream_end_) {
            buffered_offset_ = buffered_end_;
            if (step_inflate() != 0)
                return -1;
        }
        if (save_index_to_file(index_header_, indexes_, index_file_, compressed_size_) != 0) {
            return fail(errno == 0 ? EIO : errno);
        }
        delete_index_filter(index_filter_);
        index_filter_ = nullptr;
        mode_t final_mode = existed_ ? existing_mode_ : static_cast<mode_t>(0644 & ~process_umask());
        if (index_file_->fchmod(final_mode) != 0) {
            return fail(errno == 0 ? EIO : errno);
        }
        if (index_file_->close() != 0) {
            return fail(errno == 0 ? EIO : errno);
        }
        delete index_file_;
        index_file_ = nullptr;
        if (::rename(tmp_path_.c_str(), target_path_.c_str()) != 0) {
            return fail(errno == 0 ? EIO : errno);
        }
        tmp_path_.clear();
        index_finalized_ = true;
        return 0;
    }

private:
    int fail(int err) {
        error_ = err == 0 ? EIO : err;
        errno = error_;
        return -1;
    }

    int step_inflate() {
        if (stream_.avail_in == 0) {
            auto n = source_->read(input_.data(), input_.size());
            if (n < 0)
                return fail(errno);
            if (n == 0)
                return fail(EIO);
            stream_.next_in = input_.data();
            stream_.avail_in = static_cast<uInt>(n);
        }

        if (stream_.avail_out == 0) {
            stream_.next_out = output_.data();
            stream_.avail_out = static_cast<uInt>(output_.size());
        }
        auto output_offset = output_.size() - stream_.avail_out;
        auto input_before = stream_.avail_in;
        auto output_before = stream_.avail_out;
        auto ret = inflate(&stream_, Z_BLOCK);
        auto input_used = input_before - stream_.avail_in;
        auto output_produced = output_before - stream_.avail_out;
        compressed_offset_ += input_used;
        uncompressed_offset_ += output_produced;

        if (ret != Z_OK && ret != Z_STREAM_END && ret != Z_BUF_ERROR) {
            LOG_ERROR("indexed gzip inflate failed, ret `", ret);
            return fail(EIO);
        }

        if (ret == Z_STREAM_END) {
            if (stream_.avail_in > 0 || compressed_offset_ != compressed_size_) {
                LOG_ERROR("trailing data or multi-member gzip is unsupported (consumed ` of `)",
                          compressed_offset_, compressed_size_);
                return fail(EINVAL);
            }
            stream_end_ = true;
            index_header_.uncompress_file_size = uncompressed_offset_;
        } else if (build_index_ &&
                   create_index_entry(stream_, index_filter_, compressed_offset_,
                                      uncompressed_offset_, output_.data()) != 0) {
            return fail(errno == 0 ? EIO : errno);
        } else if (ret == Z_BUF_ERROR && input_used == 0 && output_produced == 0) {
            return fail(EIO);
        }

        buffered_offset_ = output_offset;
        buffered_end_ = output_offset + output_produced;
        return 0;
    }

    IFile *source_ = nullptr; // owned by the caller
    IFile *index_file_ = nullptr;
    std::string index_path_;
    std::string target_path_;
    std::string tmp_path_;
    off_t span_ = GZ_CHUNK_SIZE;
    bool build_index_ = true;
    off_t compressed_size_ = 0;
    off_t compressed_offset_ = 0;
    off_t uncompressed_offset_ = 0;
    off_t current_offset_ = 0;
    bool ready_ = false;
    bool stream_end_ = false;
    bool inflate_initialized_ = false;
    bool index_finalized_ = false;
    bool existed_ = false;
    mode_t existing_mode_ = 0;
    int error_ = 0;

    z_stream stream_{};
    IndexFileHeader index_header_{};
    INDEX indexes_;
    IndexFilterRecorder *index_filter_ = nullptr;
    std::array<unsigned char, WINSIZE> input_{};
    std::array<unsigned char, WINSIZE> output_{};
    size_t buffered_offset_ = 0;
    size_t buffered_end_ = 0;
};

} // namespace

photon::fs::IFile *open_gzfile_adaptor(photon::fs::IFile *source) {
    if (source == nullptr) {
        errno = EINVAL;
        return nullptr;
    }
    auto *file = new IndexedGzFile(source, nullptr, GZ_CHUNK_SIZE, /*build_index=*/false);
    if (!file->ready()) {
        int err = file->error() == 0 ? EIO : file->error();
        delete file;
        errno = err;
        return nullptr;
    }
    return file;
}

photon::fs::IFile *open_indexed_gzfile_adaptor(photon::fs::IFile *source,
                                               const char *index_path, off_t span) {
    if (source == nullptr || index_path == nullptr ||
        span < static_cast<off_t>(DEFLATE_BLOCK_UNCOMPRESS_MAX_SIZE) ||
        span > static_cast<off_t>(std::numeric_limits<int32_t>::max())) {
        errno = EINVAL;
        return nullptr;
    }
    auto *file = new IndexedGzFile(source, index_path, span, /*build_index=*/true);
    if (!file->ready()) {
        int err = file->error() == 0 ? EIO : file->error();
        delete file;
        errno = err;
        return nullptr;
    }
    return file;
}
