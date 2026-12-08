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
#include <photon/fs/filesystem.h>
#include <photon/fs/forwardfs.h>
#include <sys/uio.h>

// The code between a tool and a file that it writes (the ext file system, the
// tar and zfile code, a destructor) can drop the result of a read or a write.
// The tool then reports success for an output that is not complete.
//
// watch_failures gives a file that sends each call to `file` and records a
// read, a write, a sync, an fstat, an fallocate, an ftruncate or a close that
// fails, and a write that is short. The file system form gives such a file
// for each file that it opens. After such a failure io_failed() is true, and
// a tool tests it before it reports success.

inline bool &watched_io_failed() {
    static bool failed = false;
    return failed;
}

inline bool io_failed() {
    return watched_io_failed();
}

class WatchedFile : public photon::fs::ForwardFile_Ownership {
public:
    WatchedFile(photon::fs::IFile *file, bool ownership)
        : photon::fs::ForwardFile_Ownership(file, ownership) {
    }
    ssize_t read(void *buf, size_t count) override {
        return got(m_file->read(buf, count));
    }
    ssize_t pread(void *buf, size_t count, off_t offset) override {
        return got(m_file->pread(buf, count, offset));
    }
    ssize_t preadv(const struct iovec *iov, int iovcnt, off_t offset) override {
        return got(m_file->preadv(iov, iovcnt, offset));
    }
    ssize_t write(const void *buf, size_t count) override {
        return wrote(m_file->write(buf, count), count);
    }
    ssize_t pwrite(const void *buf, size_t count, off_t offset) override {
        return wrote(m_file->pwrite(buf, count, offset), count);
    }
    ssize_t pwritev(const struct iovec *iov, int iovcnt, off_t offset) override {
        size_t count = 0;
        for (int i = 0; i < iovcnt; i++)
            count += iov[i].iov_len;
        return wrote(m_file->pwritev(iov, iovcnt, offset), count);
    }
    int fstat(struct stat *buf) override {
        return done(m_file->fstat(buf));
    }
    int fsync() override {
        return done(m_file->fsync());
    }
    int fdatasync() override {
        return done(m_file->fdatasync());
    }
    int fallocate(int mode, off_t offset, off_t len) override {
        return done(m_file->fallocate(mode, offset, len));
    }
    int ftruncate(off_t length) override {
        return done(m_file->ftruncate(length));
    }
    int close() override {
        return done(photon::fs::ForwardFile_Ownership::close());
    }

private:
    // A read can be short at the end of a file. Only an error is a failure.
    static ssize_t got(ssize_t ret) {
        if (ret < 0)
            watched_io_failed() = true;
        return ret;
    }
    // Most callers do not write the rest after a short write. The index log
    // of a writable layer does, and the tool fails then too: this file cannot
    // tell the two apart.
    static ssize_t wrote(ssize_t ret, size_t count) {
        if (ret != (ssize_t)count)
            watched_io_failed() = true;
        return ret;
    }
    static int done(int ret) {
        if (ret != 0)
            watched_io_failed() = true;
        return ret;
    }
};

class WatchedFS : public photon::fs::ForwardFS {
public:
    explicit WatchedFS(photon::fs::IFileSystem *fs) : photon::fs::ForwardFS(fs) {
    }
    photon::fs::IFile *open(const char *pathname, int flags) override {
        return watch(m_fs->open(pathname, flags));
    }
    photon::fs::IFile *open(const char *pathname, int flags, mode_t mode) override {
        return watch(m_fs->open(pathname, flags, mode));
    }

private:
    static photon::fs::IFile *watch(photon::fs::IFile *file) {
        return file ? new WatchedFile(file, true) : nullptr;
    }
};

inline photon::fs::IFile *watch_failures(photon::fs::IFile *file, bool ownership) {
    return new WatchedFile(file, ownership);
}

inline photon::fs::IFileSystem *watch_failures(photon::fs::IFileSystem *fs) {
    return new WatchedFS(fs);
}
