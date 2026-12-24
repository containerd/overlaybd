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

#include <string>
#include <vector>
#include <photon/fs/filesystem.h>
#include <photon/fs/virtual-file.h>
#include <photon/net/socket.h>

// Resolve a path through parent and final-component symlinks.
// Returns false and sets errno_out on malformed, dangling-parent, or looped paths.
bool resolve_index_path(const std::string &path, std::string &resolved, int &errno_out);

class IIndexedGzFile {
public:
    virtual ~IIndexedGzFile() = default;
    // Drain any remaining gzip stream/trailer and persist the index file.
    virtual int finalize_index() = 0;
};

class IGzFile :  public photon::fs::VirtualReadOnlyFile {
public :
    // return full filename of gzip index
    virtual std::string save_index() = 0;
    virtual std::string sha256_checksum() = 0;
};

photon::fs::IFile* open_gzfile_adaptor(const char *path);
photon::fs::IFile* open_gzfile_adaptor(photon::fs::IFile *source);
// Read a local gzip stream once while building its TurboOCI gzip index.
photon::fs::IFile* open_indexed_gzfile_adaptor(photon::fs::IFile *source,
    const char *index_path, off_t span);
IGzFile* open_gzstream_file(IStream *sock, ssize_t st_size,
    bool save_index = true, const char *uid = nullptr, const char *workdir = nullptr);
