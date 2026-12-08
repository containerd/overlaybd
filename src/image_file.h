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
#pragma once

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <list>
#include <map>
#include <string>
#include <sys/types.h>
#include <thread>
#include <unistd.h>
#include <sys/stat.h>
#include "image_service.h"
#include "bk_download.h"
#include "config.h"
#include "image_service.h"
#include "prefetch.h"
#include <photon/common/alog.h>
#include <photon/fs/filesystem.h>
#include <photon/fs/forwardfs.h>
#include <photon/thread/thread11.h>
#include "overlaybd/lsmt/file.h"

static std::string COMMIT_FILE_NAME = "overlaybd.commit";
static std::string SEALED_FILE_NAME = "overlaybd.sealed";
static std::string LEGACY_COMMIT_FILE_NAME = ".commit";

struct UpperCreateOpts;

class ImageFile : public photon::fs::ForwardFile {
public:
    ImageFile(ImageConfigNS::ImageConfig &_conf, ImageService &is, const std::string &dev_id, const char *_config_path)
        : ForwardFile(nullptr), image_service(is), m_lower_file(nullptr), config_path(_config_path) {
        conf.CopyFrom(_conf, conf.GetAllocator());
        m_exception = "";
        if(image_service.register_image_file(dev_id, this) != 0) { // register itself
            set_failed("duplicated dev id: " + dev_id);
            return;
        }
        m_dev_id = dev_id;
        m_status = init_image_file();
        if (m_status == 1) {
            struct stat st;
            fstat(&st);
            LOG_INFO("new imageFile, bs: `, size: `", block_size, size);
        }
    }

    ~ImageFile() {
        m_status = -1;
        image_service.unregister_image_file(m_dev_id); // unregister itself
        if (dl_thread_jh != nullptr)
            photon::thread_join(dl_thread_jh);
        delete m_prefetcher;
        if (m_file) {
            m_file->close();
            delete m_file;
        }
        if (m_lower_file) delete m_lower_file;
        if (m_upper_file) delete m_upper_file;
    }

    // The destructor does not report a failed close of the files of the
    // writable layer. The download thread and the prefetcher use the layers,
    // thus they stop first, as in the destructor.
    int close() override {
        m_status = -1;
        if (dl_thread_jh != nullptr) {
            photon::thread_join(dl_thread_jh);
            dl_thread_jh = nullptr;
        }
        delete m_prefetcher;
        m_prefetcher = nullptr;
        int ret = m_file ? m_file->close() : 0;
        if (m_upper_file && m_upper_file->close() != 0)
            ret = -1;
        return ret;
    }

    int fstat(struct stat *buf) override {
        int ret = m_file->fstat(buf);
        if (ret != 0)
            return ret;
        block_size = conf.block4k() ? 4096 : buf->st_blksize;
        if (block_size == 0)
            block_size = 512;
        size = buf->st_size;
        num_lbas = size / block_size;
        buf->st_blksize = block_size;
        return 0;
    }

    ssize_t pread(void *buf, size_t count, off_t offset) override {
        return m_file->pread(buf, count, offset);
    }

    ssize_t pwrite(const void *buf, size_t count, off_t offset) override {
        if (read_only)
            LOG_ERROR_RETURN(EROFS, -1, "writing read only file");
        return m_file->pwrite(buf, count, offset);
    }

    ssize_t pwritev(const struct iovec *iov, int iovcnt, off_t offset) override {
        if (read_only)
            LOG_ERROR_RETURN(EROFS, -1, "writing read only file");
        return m_file->pwritev(iov, iovcnt, offset);
    }

    ssize_t preadv(const struct iovec *iov, int iovcnt, off_t offset) override {
        return m_file->preadv(iov, iovcnt, offset);
    }

    int fsync() override {
        return m_file->fsync();
    }

    int fdatasync() override {
        return m_file->fdatasync();
    }

    int sync_file_range(off_t offset, off_t nbytes, unsigned int flags) override {
        return m_file->sync_file_range(offset, nbytes, flags);
    }

    int fallocate(int mode, off_t offset, off_t len) override {
        return m_file->fallocate(mode, offset, len);
    }

    void set_auth_failed();
    int open_lower_layer(IFile *&file, ImageConfigNS::LayerConfig &layer, int index);

    std::string m_exception;
    int m_status = 0; // 0: not started, 1: running, -1 exit

    size_t size;
    uint64_t num_lbas;
    uint32_t block_size;
    bool read_only = false;

    // a merged view after stack all layers.
    IFile* get_base() {
        return m_file;
    }

    int compact(IFile *as);

    int create_snapshot(const char *new_config_path);

    // Resize the block device (and optionally the ext4 filesystem).
    // target_size: new block device size in bytes.
    // resize_fs: if true, also resize the ext4 filesystem to match.
    int resize(uint64_t target_size, bool resize_fs = false);

private:
    Prefetcher *m_prefetcher = nullptr;
    ImageConfigNS::ImageConfig conf;
    const std::string config_path;
    std::list<BKDL::BkDownload *> dl_list;
    photon::join_handle *dl_thread_jh = nullptr;
    ImageService &image_service;
    photon::fs::IFile *m_lower_file = nullptr;
    photon::fs::IFile *m_upper_file = nullptr;
    std::string m_dev_id = "";

    int init_image_file();
    template<typename...Ts> void set_failed(const Ts&...xs);
    LSMT::IFileRO *open_lowers(std::vector<ImageConfigNS::LayerConfig> &, bool &);
    LSMT::IFileRW *open_upper(ImageConfigNS::UpperConfig &,
                              const UpperCreateOpts *create_opts = nullptr);

    // discards an uncommitted snapshot, must run before any layer is opened
    int recover_pending_snapshot();
    // moves pointers only
    void swap_snapshot_layers(LSMT::IFileRW *upper_file);

    IFile *open_localfile(ImageConfigNS::LayerConfig &layer, std::string &opened);
    IFile *__open_ro_file(const std::string &);
    IFile *__open_ro_target_file(const std::string &);
    IFile *__open_ro_remote(const std::string &dir, const std::string &, const uint64_t, int);
    IFile *__open_ro_target_remote(const std::string &dir, const std::string &, const uint64_t, int);

    // size_t seek_data(off_t begin, off_t end);
    void start_bk_dl_thread();

    // serializes the snapshots of the same device
    photon::mutex m_snapshot_mtx;
};
