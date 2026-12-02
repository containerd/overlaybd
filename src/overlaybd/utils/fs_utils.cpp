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

#include "fs_utils.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <string>

int mkdir_p(const std::string &path, mode_t mode) {
    if (path.empty())
        return -1;
    for (size_t i = 1; i < path.size(); i++) {
        if (path[i] != '/')
            continue;
        auto sub = path.substr(0, i);
        if (::mkdir(sub.c_str(), mode) != 0 && errno != EEXIST)
            return -1;
    }
    if (::mkdir(path.c_str(), mode) != 0 && errno != EEXIST)
        return -1;
    return 0;
}

// Removes `name` under `parent_fd` without following symlinks. A directory
// replaced between the check and the open is rejected by comparing identity.
static int rm_rf_at(int parent_fd, const char *name) {
    struct ::stat st;
    if (::fstatat(parent_fd, name, &st, AT_SYMLINK_NOFOLLOW) != 0)
        return errno == ENOENT ? 0 : -1;
    if (!S_ISDIR(st.st_mode))
        return ::unlinkat(parent_fd, name, 0);

    int fd = ::openat(parent_fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return -1;
    struct ::stat opened;
    if (::fstat(fd, &opened) != 0 || opened.st_dev != st.st_dev || opened.st_ino != st.st_ino) {
        ::close(fd);
        errno = ESTALE;
        return -1;
    }
    ::DIR *dir = ::fdopendir(fd);
    if (dir == nullptr) {
        ::close(fd);
        return -1;
    }
    int ret = 0;
    while (auto *ent = ::readdir(dir)) {
        std::string entry(ent->d_name);
        if (entry == "." || entry == "..")
            continue;
        if (rm_rf_at(::dirfd(dir), ent->d_name) != 0)
            ret = -1;
    }
    ::closedir(dir);
    if (::unlinkat(parent_fd, name, AT_REMOVEDIR) != 0 && ret == 0)
        ret = -1;
    return ret;
}

int rm_rf_contents(int dirfd) {
    int fd = ::dup(dirfd);
    if (fd < 0)
        return -1;
    ::DIR *dir = ::fdopendir(fd);
    if (dir == nullptr) {
        ::close(fd);
        return -1;
    }
    int ret = 0;
    while (auto *ent = ::readdir(dir)) {
        std::string entry(ent->d_name);
        if (entry == "." || entry == "..")
            continue;
        if (rm_rf_at(::dirfd(dir), ent->d_name) != 0)
            ret = -1;
    }
    ::closedir(dir);
    return ret;
}

int rm_rf(const std::string &path) {
    if (path.empty())
        return -1;
    std::string parent = ".", name = path;
    auto slash = path.find_last_of('/');
    if (slash != std::string::npos) {
        name = path.substr(slash + 1);
        parent = slash == 0 ? "/" : path.substr(0, slash);
    }
    if (name.empty() || name == "." || name == "..") {
        errno = EINVAL;
        return -1;
    }
    int fd = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    int ret = rm_rf_at(fd, name.c_str());
    ::close(fd);
    return ret;
}