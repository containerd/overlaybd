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

#include <cstddef>
#include <photon/common/alog.h>
#include <photon/fs/localfs.h>
#include <photon/fs/aligned-file.h>
#include <photon/fs/virtual-file.h>
#include <photon/fs/extfs/extfs.h>
#include <photon/photon.h>
#include "../overlaybd/lsmt/file.h"
#include "../overlaybd/zfile/zfile.h"
#include "../overlaybd/tar/libtar.h"
#include "../overlaybd/tar/erofs/liberofs.h"
#include "../overlaybd/gzindex/gzfile.h"
#include "../overlaybd/gzip/gz.h"
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <memory>
#include <string>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include "../image_service.h"
#include "../image_file.h"
#include "CLI11.hpp"
#include "comm_func.h"

using namespace std;
using namespace photon::fs;

namespace {

bool same_index_path(const std::string &lhs, const std::string &rhs) {
    if (lhs.empty() || rhs.empty())
        return false;
    std::string clhs, crhs;
    int lhs_err = 0, rhs_err = 0;
    if (!resolve_index_path(lhs, clhs, lhs_err) || !resolve_index_path(rhs, crhs, rhs_err))
        return false;
    return clhs == crhs;
}

int inspect_config_gzip_indexes(ImageConfigNS::ImageConfig &cfg, const std::string &gz_index_path,
                                bool &needs_prebuild) {
    struct stat dst;
    const bool dst_exists = ::stat(gz_index_path.c_str(), &dst) == 0;
    auto inspect = [&](const std::string &path) -> int {
        if (path.empty())
            return 0;
        if (same_index_path(path, gz_index_path)) {
            needs_prebuild = true;
            return 0;
        }
        // Atomic rename replaces only one directory entry, leaving hard links stale.
        struct stat configured;
        if (dst_exists && ::stat(path.c_str(), &configured) == 0 &&
            configured.st_dev == dst.st_dev && configured.st_ino == dst.st_ino) {
            const auto message = "configured gzipIndex '" + path + "' and --gz_index_path '" +
                                 gz_index_path + "' are hard-link aliases of the same inode; "
                                                 "pass the same path or a symlink instead";
            LOG_ERROR("`", message);
            fprintf(stderr, "%s\n", message.c_str());
            return -1;
        }
        return 0;
    };

    auto upper = cfg.upper();
    if (!upper.target().empty() && inspect(upper.gzipIndex()) != 0)
        return -1;
    for (auto &layer : cfg.lowers()) {
        if (inspect(layer.gzipIndex()) != 0)
            return -1;
    }
    return 0;
}

} // namespace

int dump_tar_headers(IFile *src_file, IFile *dst_file) {
    auto tar = new UnTar(src_file, nullptr, 0, 4096, nullptr, false);
    DEFER(delete tar);
    auto obj_count = tar->dump_tar_headers(dst_file);
    if (obj_count < 0) {
        return -1;
    }
    LOG_INFO("objects count: `", obj_count);
    return 0;
}

int main(int argc, char **argv) {
    std::string image_config_path, input_path, gz_index_path, config_path, fstype;
    bool raw = false, mkfs = false, verbose = false;
    bool export_tar_headers = false, import_tar_headers = false;

    CLI::App app{"this is turboOCI-apply, apply OCIv1 tar layer to 'Overlaybd-TurboOCI v1' format"};
    app.add_flag("--mkfs", mkfs, "mkfs before apply")->default_val(false);
    app.add_option("--fstype", fstype, "filesystem type")->default_val("ext4");
    app.add_flag("--verbose", verbose, "output debug info")->default_val(false);
    app.add_option("--service_config_path", config_path, "overlaybd image service config path")
        ->type_name("FILEPATH")
        ->default_val("/etc/overlaybd/overlaybd.json")
        ->check(CLI::ExistingFile);
    app.add_option("--gz_index_path", gz_index_path,
                   "build gzip index if layer is gzip, only used with turboOCI")
        ->type_name("FILEPATH")
        ->default_val("gzip.meta");
    app.add_flag("--import", import_tar_headers, "generate turboOCI file from <input_path>")
        ->default_val(false);
    app.add_flag("--export", export_tar_headers, "export tar meta from <input_path>")
        ->default_val(false);
    app.add_option("input_path", input_path, "input OCIv1 tar(gz) layer path")
        ->type_name("FILEPATH")
        ->check(CLI::ExistingFile)
        ->required();
    app.add_option("image_config_path", image_config_path, "overlaybd image config path")
        ->type_name("FILEPATH");
    //->check(CLI::ExistingFile)->required();
    CLI11_PARSE(app, argc, argv);
    set_log_output_level(verbose ? 0 : 1);
    photon::init(photon_event_engine_from_config(config_path), photon::INIT_IO_DEFAULT);
    DEFER({ photon::fini(); });

    photon::fs::IFile *src_file = nullptr;
    auto tarf = open_file(input_path.c_str(), O_RDONLY, 0666);
    if (ZFile::is_zfile(tarf) == 1) {
        tarf = ZFile::zfile_open_ro(tarf, true, true);
    }
    const bool gz_layer = is_gzfile(tarf);
    bool owns_src_file = false;
    bool indexed_source = false;
    bool preindexed = false;
    DEFER({
        if (owns_src_file)
            delete src_file;
        delete tarf;
    });

    auto open_source = [&]() -> int {
        if (gz_layer) {
            // Build the gzip index from the same inflate stream that feeds UnTar/LibErofs.
            // This removes the previous full second pass over the compressed layer.
            if (tarf->lseek(0, 0) < 0)
                LOG_ERROR_RETURN(0, -1, "failed to rewind gzip layer");
            src_file = open_indexed_gzfile_adaptor(tarf, gz_index_path.c_str(), 1024 * 1024);
            if (src_file == nullptr)
                LOG_ERRNO_RETURN(0, -1, "failed to open indexed gzip layer");
            owns_src_file = true;
            indexed_source = true;
        } else {
            src_file = tarf;
        }
        return 0;
    };
    auto finalize_indexed_source = [&]() -> int {
        if (!indexed_source)
            return 0;
        auto *indexed = dynamic_cast<IIndexedGzFile *>(src_file);
        return indexed == nullptr ? -1 : indexed->finalize_index();
    };
    if (export_tar_headers) {
        auto *dst_file = open_localfile_adaptor(image_config_path.c_str(),
                                                O_TRUNC | O_CREAT | O_RDWR, 0644);
        if (dst_file == nullptr) {
            LOG_ERRNO_RETURN(0, -1, "create dst file failed.");
        }
        DEFER(delete dst_file);
        if (open_source() != 0)
            return -1;
        auto ret = dump_tar_headers(src_file, dst_file);
        if (ret < 0 || finalize_indexed_source() != 0)
            return -1;
        return 0;
    }
    auto lfs = new_localfs_adaptor();
    DEFER(delete lfs);
    if (lfs->access(image_config_path.c_str(), 0) != 0) {
        LOG_ERROR_RETURN(0, -1, "can't found overlaybd config: `", image_config_path);
    }

    ImageService *imgservice = create_image_service(config_path.c_str());
    if (imgservice == nullptr) {
        fprintf(stderr, "failed to create image service\n");
        return -1;
    }
    DEFER(delete imgservice);

    // Inspect image config only when schema-valid; invalid configs fall through to
    // create_image_file() so resultFile failure reporting is preserved.
    ImageConfigNS::ImageConfig cfg;
    const bool cfg_valid = cfg.ParseJSON(image_config_path) && cfg.is_valid();

    bool needs_prebuild = false;
    if (gz_layer && cfg_valid && inspect_config_gzip_indexes(cfg, gz_index_path, needs_prebuild) != 0)
        return -1;

    // If image config references --gz_index_path (e.g. upper.gzipIndex or a lower
    // layer's gzipIndex), ImageService::create_image_file() opens it without O_CREAT
    // during setup, so pre-build and retain the finalized index first. Incomplete
    // indexes are removed by ~IndexedGzFile() if pre-indexing fails.
    if (needs_prebuild) {
        if (tarf->lseek(0, 0) < 0)
            LOG_ERROR_RETURN(0, -1, "failed to rewind gzip layer");
        auto *preindex_file = open_indexed_gzfile_adaptor(tarf, gz_index_path.c_str(), 1024 * 1024);
        if (preindex_file == nullptr)
            LOG_ERRNO_RETURN(0, -1, "failed to open indexed gzip layer");
        auto *finalizer = dynamic_cast<IIndexedGzFile *>(preindex_file);
        int res = (finalizer == nullptr) ? -1 : finalizer->finalize_index();
        delete preindex_file;
        if (res != 0)
            return -1;
        preindexed = true;
        if (tarf->lseek(0, 0) < 0)
            LOG_ERROR_RETURN(0, -1, "failed to rewind gzip layer");
        src_file = open_gzfile_adaptor(tarf);
        if (src_file == nullptr)
            LOG_ERRNO_RETURN(0, -1, "failed to open gzip layer");
        owns_src_file = true;
    }

    photon::fs::IFile *imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    if (imgfile == nullptr) {
        fprintf(stderr, "failed to create image file\n");
        return -1;
    }
    DEFER(delete imgfile);

    // for now, buffer_file can't be used with turboOCI
    if (fstype == "erofs") {
        if (!cfg_valid) {
            fprintf(stderr, "failed to parse or validate image config\n");
            return -1;
        }
        if (!preindexed && open_source() != 0)
            return -1;

        auto tar = new LibErofs(imgfile, 4096, import_tar_headers);
        DEFER(delete tar);
        if (tar->extract_tar(src_file, true, cfg.lowers().size() == 0) < 0) {
            fprintf(stderr, "failed to extract\n");
            return -1;
        }
    } else {
        auto aligned_file = new_aligned_file_adaptor(imgfile, 4096, true, false);
        DEFER(delete aligned_file);
        if (mkfs && make_extfs(aligned_file) < 0) {
            fprintf(stderr, "mkfs failed, %s\n", strerror(errno));
            return -1;
        }
        auto target = new_extfs(aligned_file, false);
        if (target == nullptr) {
            fprintf(stderr, "new extfs failed, %s\n", strerror(errno));
            return -1;
        }
        DEFER(delete target);
        if (!preindexed && open_source() != 0)
            return -1;

        photon::fs::IFile *base_file = raw ? nullptr : ((ImageFile *)imgfile)->get_base();
        bool gen_turboOCI = true;
        int option = (import_tar_headers ? TAR_IGNORE_CRC : 0);
        auto tar =
            new UnTar(src_file, target, option, 4096, base_file, gen_turboOCI, import_tar_headers);
        DEFER(delete tar);
        if (tar->extract_all() < 0) {
            fprintf(stderr, "failed to extract\n");
            return -1;
        }
    }
    if (finalize_indexed_source() != 0) {
        fprintf(stderr, "failed to finalize gzip index\n");
        return -1;
    }
    fprintf(stdout, "turboOCI-apply done\n");
    return 0;
}
