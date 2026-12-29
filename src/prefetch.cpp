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
#include <atomic>
#include <cerrno>
#include <memory>
#include <mutex>
#include <limits>
#include <string>
#include <vector>
#include <map>
#include <queue>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <fstream>
#include <regex>

#include "prefetch.h"
#include "tools/comm_func.h"
#include "overlaybd/lsmt/file.h"
#include "overlaybd/zfile/crc32/crc32c.h"

#include <photon/common/alog.h>
#include <photon/common/alog-stdstring.h>
#include <photon/fs/forwardfs.h>
#include <photon/fs/localfs.h>
#include <photon/thread/thread11.h>
#include <photon/fs/filesystem.h>
#include <photon/fs/fiemap.h>
#include <photon/fs/path.h>
#include <photon/common/enumerable.h>
#include <photon/fs/extfs/extfs.h>


using namespace std;

class PrefetcherImpl;

class PrefetchFile : public ForwardFile_Ownership {
public:
    PrefetchFile(IFile *src_file, uint32_t layer_index, Prefetcher *prefetcher);

    ssize_t pread(void *buf, size_t count, off_t offset) override;

private:
    uint32_t m_layer_index;
    PrefetcherImpl *m_prefetcher;
};

class PrefetcherImpl : public Prefetcher {
public:

    PrefetcherImpl(int concurrency) : m_concurrency(concurrency) {
        m_mode = Mode::Replay;
    };
    explicit PrefetcherImpl(const string &trace_file_path, int concurrency) : m_concurrency(concurrency) {
        // Detect mode
        size_t file_size = 0;
        m_mode = detect_mode(trace_file_path, &file_size);
        m_lock_file_path = trace_file_path + ".lock";
        m_ok_file_path = trace_file_path + ".ok";
        LOG_INFO("Prefetch: run with mode `, trace file is `", m_mode, trace_file_path);

        // Open trace file
        if (m_mode != Mode::Disabled) {
            int flags = m_mode == Mode::Record ? O_WRONLY : O_RDONLY;
            m_trace_file =
                open_localfile_adaptor(trace_file_path.c_str(), flags, 0666);
        }

        // Loop detect lock file if going to record
        if (m_mode == Mode::Record) {
            int lock_fd = open(m_lock_file_path.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_EXCL, 0666);
            close(lock_fd);
            auto th = photon::thread_create11(&PrefetcherImpl::detect_lock, this);
            m_detect_thread = photon::thread_enable_join(th);
        }

        // Reload if going to replay
        if (m_mode == Mode::Replay) {
            if (reload(file_size) != 0) {
                m_mode = Mode::Disabled;
                LOG_ERROR("Prefetch: disabling replay after trace reload failed");
            }
        }
    }

    virtual ~PrefetcherImpl() {
        if (m_mode == Mode::Record) {
            m_record_stopped.store(true, std::memory_order_release);
            if (m_detect_thread_interruptible.load(std::memory_order_acquire)) {
                photon::thread_shutdown((photon::thread *)m_detect_thread);
            }
            photon::thread_join(m_detect_thread);
            dump();

        } else if (m_mode == Mode::Replay) {
            m_replay_stopped.store(true, std::memory_order_release);
            if (m_replay_thread) {
                {
                    std::lock_guard<std::mutex> lock(m_replay_mtx);
                    for (auto th : m_replay_threads) {
                        if (th) {
                            photon::thread_shutdown((photon::thread *)th);
                        }
                    }
                }
                photon::thread_join(m_replay_thread);
                m_replay_thread = nullptr;
            }
        }

        if (m_trace_file != nullptr) {
            safe_delete(m_trace_file);
        }
    }

    IFile *new_prefetch_file(IFile *src_file, uint32_t layer_index) override {
        return new PrefetchFile(src_file, layer_index, this);
    }

    virtual int record(TraceOp op, uint32_t layer_index, size_t count, off_t offset) override {
        if (m_record_stopped.load(std::memory_order_acquire)) {
            return 0;
        }
        TraceFormat trace = {op, layer_index, count, offset};
        m_record_array.push_back(trace);
        return 0;
    }

    void do_replay() {
        struct timeval start;
        gettimeofday(&start, NULL);
        auto records = m_replay_queue.size();
        if (records == 0) {
            return;
        }
        LOG_INFO("Prefetch: Replay ` records from ` layers, concurrency `",
                 m_replay_queue.size(), m_src_files.size(), m_concurrency);
        for (int i = 0; i < m_concurrency; ++i) {
            auto th = photon::thread_create11(&PrefetcherImpl::replay_worker_thread, this);
            auto join_handle = photon::thread_enable_join(th);
            std::lock_guard<std::mutex> lock(m_replay_mtx);
            m_replay_threads.push_back(join_handle);
        }
        for (size_t i = 0; ; ++i) {
            photon::join_handle *th = nullptr;
            {
                std::lock_guard<std::mutex> lock(m_replay_mtx);
                if (i >= m_replay_threads.size())
                    break;
                th = m_replay_threads[i];
                m_replay_threads[i] = nullptr;
            }
            if (th) {
                photon::thread_join(th);
            }
        }
        struct timeval end;
        gettimeofday(&end, NULL);
        uint64_t elapsed = 1000000UL * (end.tv_sec - start.tv_sec) + end.tv_usec - start.tv_usec;
        LOG_INFO("Prefetch: Replay ` records done, time cost ` ms", records, elapsed / 1000);
    }

    virtual int replay(const IFile* imagefile) override {
        if (m_mode != Mode::Replay) {
            return -1;
        }
        if (m_replay_queue.empty() || m_src_files.empty()) {
            return 0;
        }
        auto th = photon::thread_create11(&PrefetcherImpl::do_replay, this);
        m_replay_thread = photon::thread_enable_join(th);
        return 0;
    }

    int replay_worker_thread() {
        auto buf = new char[MAX_IO_SIZE];
        DEFER(delete []buf);
        map<uint32_t, off_t> layer_sizes;
        while (!m_replay_queue.empty() && !m_replay_stopped.load(std::memory_order_acquire)) {
            auto trace = m_replay_queue.front();
            m_replay_queue.pop();
            if (!valid_trace(trace)) {
                LOG_WARN("Prefetch: skipping invalid replay record: `", trace);
                continue;
            }
            auto iter = m_src_files.find(trace.layer_index);
            if (iter == m_src_files.end()) {
                continue;
            }
            auto src_file = iter->second;
            if (trace.op == PrefetcherImpl::TraceOp::READ) {
                auto size = layer_sizes.find(trace.layer_index);
                if (size == layer_sizes.end()) {
                    struct stat st = {};
                    off_t layer_size = -1;
                    if (src_file->fstat(&st) != 0) {
                        LOG_WARN("Prefetch: replay fstat failed: `, layer `",
                                 ERRNO(), trace.layer_index);
                    } else if (st.st_size < 0) {
                        LOG_WARN("Prefetch: invalid size for layer `", trace.layer_index);
                    } else {
                        layer_size = st.st_size;
                    }
                    size = layer_sizes.emplace(trace.layer_index, layer_size).first;
                }
                if (size->second < 0 || trace.offset > size->second ||
                    trace.count > static_cast<uint64_t>(size->second - trace.offset)) {
                    LOG_WARN("Prefetch: skipping replay range outside layer: `", trace);
                    continue;
                }
                ssize_t n_read = src_file->pread(buf, trace.count, trace.offset);
                if (n_read != (ssize_t)trace.count) {
                    LOG_WARN("Prefetch: replay pread failed: `, `, expect: `, got: `", ERRNO(),
                              trace, trace.count, n_read);
                    continue;
                }
            }
        }
        return 0;
    }

    void register_src_file(uint32_t layer_index, IFile *src_file) {
        m_src_files[layer_index] = src_file;
    }

// private:
    struct TraceFormat {
        TraceOp op;
        uint32_t layer_index;
        size_t count;
        off_t offset;
    };

    struct TraceHeader {
        uint32_t magic = 0;
        size_t data_size = 0;
        uint32_t checksum = 0;
    };

    static const int MAX_IO_SIZE = 1024 * 1024;
    static const uint32_t TRACE_MAGIC = 3270449184; // CRC32 of `Container Image Trace Format`

    static bool valid_trace(const TraceFormat &trace) {
        return (trace.op == TraceOp::READ || trace.op == TraceOp::WRITE) &&
               trace.count > 0 && trace.count <= MAX_IO_SIZE && trace.offset >= 0 &&
               trace.count <= static_cast<uint64_t>(numeric_limits<off_t>::max() - trace.offset);
    }

    vector<TraceFormat> m_record_array;
    queue<TraceFormat> m_replay_queue;
    map<uint32_t, IFile *> m_src_files;
    std::mutex m_replay_mtx;
    vector<photon::join_handle *> m_replay_threads;
    photon::join_handle *m_replay_thread = nullptr;
    photon::join_handle *m_detect_thread = nullptr;
    std::atomic<bool> m_detect_thread_interruptible{false};
    string m_lock_file_path;
    string m_ok_file_path;
    IFile *m_trace_file = nullptr;
    std::atomic<bool> m_replay_stopped{false};
    std::atomic<bool> m_record_stopped{false};
    bool m_buffer_released = false;
    int m_concurrency;

    int dump() {
        if (m_trace_file == nullptr) {
            return 0;
        }

        if (access(m_ok_file_path.c_str(), F_OK) != 0) {
            unlink(m_ok_file_path.c_str());
        }

        auto close_trace_file = [&]() {
            if (m_trace_file != nullptr) {
                m_trace_file->close();
                m_trace_file = nullptr;
            }
        };
        DEFER(close_trace_file());

        TraceHeader hdr = {};
        hdr.magic = TRACE_MAGIC;
        hdr.checksum = 0; // calculate and re-write checksum later
        hdr.data_size = sizeof(TraceFormat) * m_record_array.size();

        ssize_t n_written = m_trace_file->write(&hdr, sizeof(TraceHeader));
        if (n_written != sizeof(TraceHeader)) {
            m_trace_file->ftruncate(0);
            LOG_ERRNO_RETURN(0, -1, "Prefetch: dump write header failed");
        }

        for (auto &each : m_record_array) {
            hdr.checksum = crc32::crc32c_extend(&each, sizeof(TraceFormat), hdr.checksum);
            n_written = m_trace_file->write(&each, sizeof(TraceFormat));
            if (n_written != sizeof(TraceFormat)) {
                m_trace_file->ftruncate(0);
                LOG_ERRNO_RETURN(0, -1, "Prefetch: dump write content failed");
            }
        }

        n_written = m_trace_file->pwrite(&hdr, sizeof(TraceHeader), 0);
        if (n_written != sizeof(TraceHeader)) {
            m_trace_file->ftruncate(0);
            LOG_ERRNO_RETURN(0, -1, "Prefetch: dump write header(checksum) failed");
        }

        unlink(m_lock_file_path.c_str());

        int ok_fd = open(m_ok_file_path.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_EXCL, 0666);
        if (ok_fd < 0) {
            LOG_ERRNO_RETURN(0, -1, "Prefetch: open OK file failed");
        }
        close(ok_fd);
        LOG_INFO("Prefetch: Record ` records", m_record_array.size());
        return 0;
    }

    int reload(size_t trace_file_size) {
        m_replay_queue = queue<TraceFormat>();
        if (m_trace_file == nullptr) {
            LOG_ERROR_RETURN(0, -1, "Prefetch: trace file is not open");
        }
        // Reload header
        TraceHeader hdr = {};
        ssize_t n_read = m_trace_file->read(&hdr, sizeof(TraceHeader));
        if (n_read != sizeof(TraceHeader)) {
            LOG_ERRNO_RETURN(0, -1, "Prefetch: reload header failed");
        }
        if (TRACE_MAGIC != hdr.magic) {
            LOG_ERROR_RETURN(0, -1, "Prefetch: trace magic mismatch");
        }
        if (trace_file_size < sizeof(TraceHeader) ||
            hdr.data_size != trace_file_size - sizeof(TraceHeader)) {
            LOG_ERROR_RETURN(0, -1, "Prefetch: trace file size mismatch");
        }
        if (hdr.data_size % sizeof(TraceFormat) != 0) {
            LOG_ERROR_RETURN(0, -1, "Prefetch: incomplete trace record");
        }

        // Reload content
        queue<TraceFormat> traces;
        uint32_t checksum = 0;
        TraceFormat fmt = {};
        for (size_t i = 0; i < hdr.data_size / sizeof(TraceFormat); ++i) {
            n_read = m_trace_file->read(&fmt, sizeof(TraceFormat));
            if (n_read != sizeof(TraceFormat)) {
                LOG_ERRNO_RETURN(0, -1, "Prefetch: reload content failed");
            }
            checksum = crc32::crc32c_extend(&fmt, sizeof(TraceFormat), checksum);
            if (!valid_trace(fmt)) {
                LOG_ERROR_RETURN(0, -1, "Prefetch: invalid trace record: `", fmt);
            }
            // Save in memory
            traces.push(fmt);
        }

        if (checksum != hdr.checksum) {
            LOG_ERROR_RETURN(0, -1, "Prefetch: reload checksum error");
        }

        m_replay_queue.swap(traces);
        LOG_INFO("Prefetch: Reload ` records", m_replay_queue.size());
        return 0;
    }

    int detect_lock() {
        while (!m_record_stopped.load(std::memory_order_acquire)) {
            m_detect_thread_interruptible.store(true, std::memory_order_release);
            int ret = photon::thread_sleep(1);
            m_detect_thread_interruptible.store(false, std::memory_order_release);
            if (ret != 0) {
                break;
            }
            if (access(m_lock_file_path.c_str(), F_OK) != 0) {
                m_record_stopped.store(true, std::memory_order_release);
                dump();
                break;
            }
        }
        return 0;
    }

    friend LogBuffer &operator<<(LogBuffer &log, const PrefetcherImpl::TraceFormat &f);
};

class DynamicPrefetcher : public PrefetcherImpl {
public:

    const size_t MAX_FILE_SIZE = 65536;
    std::string m_prefetch_list = "";
    vector<string> files;

     DynamicPrefetcher(const std::string &prefetch_list, int concurrency) :
        PrefetcherImpl(concurrency), m_prefetch_list(prefetch_list)
    {
        reload();
    }

    ~DynamicPrefetcher() {
        // We have to stop replay thread within ~DynamicPrefetcher(). If we delay it
        // to parent class's destructor, something like PrefetcherImpl->generate_trace()
        // will cause crash.
        m_replay_stopped.store(true, std::memory_order_release);
        if (m_replay_thread) {
            photon::thread_join(m_replay_thread);
            m_replay_thread = nullptr;
        }
    }

    IFile *new_prefetch_file(IFile *src_file, uint32_t layer_index) override {
        // no need to do anything
        return src_file;
    }


    std::string trim(const std::string& str, char c) {
        if (str.empty()) {
            return str;
        }
        size_t start = 0;
        size_t end = str.size() - 1;
        while (start <= end && str[start] == c) {
            ++start;
        }
        while (end >= start && str[end] == c) {
            --end;
        }
        return str.substr(start, end - start + 1);
    }

    bool invalid_abs_path(const std::string& path) {
        const std::regex pathRegex(R"(((\/)?((([a-zA-Z0-9_\-\.]+\/)*[a-zA-Z0-9_\-\.]+\/?)|(\.\.?))?))");
        return std::regex_match(path, pathRegex);
    }

    virtual int reload(){
        std::ifstream file(m_prefetch_list);
        if (!file.is_open()) {
            LOG_ERROR_RETURN(0, -1, "open ` failed");
        }
        file.seekg(0, ios::end);
        size_t filesize = file.tellg();
        if (filesize > MAX_FILE_SIZE) {
            LOG_ERROR_RETURN(0, -1, "prefetch list file too large");
        }
        file.seekg(0, ios::beg);
        std::string line;
        while (std::getline(file, line)) {
            line = trim(line, ' ');
            if (line.empty() || !invalid_abs_path(line)) {
                continue;
            }
            LOG_DEBUG("prefetch item: `", line);
            files.push_back(line);
        }
        file.close();
        LOG_INFO("` items need prefetch.", files.size());
        return 0;
    }


    UNIMPLEMENTED(int record(TraceOp op, uint32_t layer_index, size_t count, off_t offset) override);

    int listdir(IFileSystem *fs, const string &path, vector<string> &items) {
        struct stat st;
        if (fs->stat(path.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
            LOG_ERROR_RETURN(0, -1, "` is not a directory", path);
        }
        for (auto fn : enumerable(Walker(fs, path))) {
            LOG_DEBUG("get file: `", fn.data());
            items.push_back(fn.data());
        }
        return 0;
    }

    int get_extents(IFileSystem *fs, const string &fn) {
        auto file = fs->open(fn.data(), O_RDONLY);
        if (file == nullptr) {
            LOG_ERROR_RETURN(0, -1, "invalid file path: `", fn);
        }
        DEFER(delete file);
        struct stat buf;
        file->fstat(&buf);
        uint64_t size = buf.st_size;
        photon::fs::fiemap_t<8192> fie(0, size);
        if (file->fiemap(&fie) != 0) {
            LOG_ERROR_RETURN(0, -1, "get file extents of ` failed.", fn);
        }
        uint64_t count = ((size+ LSMT::ALIGNMENT - 1) / LSMT::ALIGNMENT) * LSMT::ALIGNMENT;
        for (uint32_t i = 0; i < fie.fm_mapped_extents; i++) {
            if (m_replay_stopped.load(std::memory_order_acquire)) {
                return 0;
            }
            LOG_DEBUG("get segment: ` `", fie.fm_extents[i].fe_physical, fie.fm_extents[i].fe_length);
            TraceFormat raw_tf = {
                .op = TraceOp::READ,
                .layer_index = 0,
                .count = (fie.fm_extents[i].fe_length < count ? fie.fm_extents[i].fe_length : count),
                .offset = (off_t)fie.fm_extents[i].fe_physical,
            };
            count -= raw_tf.count;
            while ((ssize_t)raw_tf.count > 0) {
                ssize_t slice_count = raw_tf.count;
                if (slice_count > MAX_IO_SIZE) {
                    slice_count = MAX_IO_SIZE;
                }
                m_replay_queue.emplace(TraceFormat {
                    .op = raw_tf.op,
                    .layer_index = raw_tf.layer_index,
                    .count = (size_t)slice_count,
                    .offset = raw_tf.offset,
                });
                LOG_DEBUG("push replay task: `", m_replay_queue.back());
                raw_tf.count -= slice_count;
                raw_tf.offset += slice_count;
            }
        }
        return 0;
    }


    int generate_trace() {
        photon::fs::IFileSystem *fs;

        if (is_erofs_fs(m_src_files[0])) {
            fs = create_erofs_fs(m_src_files[0], 4096);
            LOG_INFO("prefetch on erofs");
        } else {
            fs = new_extfs(m_src_files[0], true);
            LOG_INFO("prefetch on ext4");
        }

        if (fs == nullptr) {
            LOG_ERROR_RETURN(0, -1, "unrecognized filesystem in dynamic prefetcher");
        }

        LOG_INFO("get file extents from overlaybd");
        // TODO: parallel get file extents via target_file->fiemap
        for (auto entry : files) {
            if (m_replay_stopped.load(std::memory_order_acquire)) {
                return 0;
            }
            vector<string> items;
            if (entry.back() == '/' || entry.back()=='*') {
                listdir(fs, entry, items);
            } else {
                items.push_back(entry);
            }
            for (auto fn : items) {
                if (m_replay_stopped.load(std::memory_order_acquire)) {
                    return 0;
                }
                if (get_extents(fs, fn)!=0) {
                    LOG_WARN("get extents failed: `", fn);
                    continue;
                }
            }
        }
        delete fs;
        return 0;
    }

    void do_replay() {
        generate_trace();
        PrefetcherImpl::do_replay();
    }

    virtual int replay(const IFile *imagefile) override {
        register_src_file(0, const_cast<IFile*>(imagefile));
        m_replay_thread = photon::thread_enable_join(photon::thread_create11(&DynamicPrefetcher::do_replay, this));
        return 0;
    }
};


LogBuffer &operator<<(LogBuffer &log, const PrefetcherImpl::TraceFormat &f) {
    return log << "Op " << char(f.op) << ", Count " << f.count << ", Offset " << f.offset
               << ", Layer_index " << f.layer_index;
}

PrefetchFile::PrefetchFile(IFile *src_file, uint32_t layer_index, Prefetcher *prefetcher)
    : ForwardFile_Ownership(src_file, true), m_layer_index(layer_index),
      m_prefetcher((PrefetcherImpl *)prefetcher) {
    if (m_prefetcher->get_mode() == PrefetcherImpl::Mode::Replay) {
        m_prefetcher->register_src_file(layer_index, src_file);
    }
}

ssize_t PrefetchFile::pread(void *buf, size_t count, off_t offset) {
    ssize_t n_read = m_file->pread(buf, count, offset);
    if (n_read == (ssize_t)count && m_prefetcher->get_mode() == PrefetcherImpl::Mode::Record) {
        m_prefetcher->record(PrefetcherImpl::TraceOp::READ, m_layer_index, count, offset);
    }
    return n_read;
}

Prefetcher *new_prefetcher(const string &trace_file_path, int concurrency) {
    auto file = open_localfile_adaptor(trace_file_path.c_str(), O_RDONLY);
    struct stat st;
    if (file == nullptr || file->fstat(&st)!=0) {
        LOG_ERROR_RETURN(0, nullptr, "open ` failed", trace_file_path);
    }
    DEFER(delete file);
    PrefetcherImpl::TraceHeader hdr = {};
    ssize_t n_read = file->read(&hdr, sizeof(PrefetcherImpl::TraceHeader));
    if ((st.st_size == 0) || ((n_read == sizeof(PrefetcherImpl::TraceHeader)) &&(PrefetcherImpl::TRACE_MAGIC == hdr.magic))) {
        return new PrefetcherImpl(trace_file_path, concurrency);
    }
    LOG_INFO("create DynamicPrefetcher(jobs: `)", concurrency);
    return new DynamicPrefetcher(trace_file_path, concurrency);
}


Prefetcher *new_dynamic_prefetcher(const string &prefetch_list, int concurrency) {
    return new DynamicPrefetcher(prefetch_list, concurrency);
}

Prefetcher::Mode Prefetcher::detect_mode(const string &trace_file_path, size_t *file_size) {
    struct stat buf = {};
    int ret = stat(trace_file_path.c_str(), &buf);
    if (file_size != nullptr) {
        *file_size = buf.st_size;
    }
    if (ret != 0) {
        return Mode::Disabled;
    } else if (buf.st_size == 0) {
        return Mode::Record;
    } else {
        return Mode::Replay;
    }
}
