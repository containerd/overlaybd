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
#include <stdlib.h>
#include <stdio.h>
#include <errno.h>
#include <inttypes.h>
#include <memory>
#include <string>
#include <unistd.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include "../overlaybd/lsmt/file.h"
#include <photon/common/alog.h>
#include <photon/fs/localfs.h>
#include <photon/fs/aligned-file.h>
#include <photon/fs/extfs/extfs.h>
#include <photon/common/uuid.h>
#include <photon/photon.h>
#include "CLI11.hpp"
#include "watch_failures.h"

using namespace std;
using namespace photon::fs;

IFile *open_file(const char *fn, int flags, mode_t mode = 0) {
    auto file = open_localfile_adaptor(fn, flags, mode, 0);
    if (!file) {
        fprintf(stderr, "failed to open file '%s', %d: %s\n", fn, errno, strerror(errno));
        exit(-1);
    }
    return file;
}



int main(int argc, char **argv) {
    uint64_t vsize;
    string parent_uuid;
    bool sparse = false;
    bool hybrid = false;
    std::string data_file_path, index_file_path, warp_index_path;
    bool build_turboOCI = false;
    bool build_fastoci = false;
    bool mkfs = false;
    bool raw = false;
    bool verbose = false;

    CLI::App app{"this is overlaybd-create"};
    app.add_option("-u", parent_uuid, "parent uuid");
    app.add_flag("-s", sparse, "create sparse RW layer")->default_val(false);
    app.add_flag("--hybrid", hybrid, "create hybrid RW layer")->default_val(false);
    app.add_flag("--turboOCI", build_turboOCI, "commit using turboOCI format")->default_val(false);
    app.add_flag("--fastoci", build_fastoci, "commit using turboOCI format(depracated)")->default_val(false);
    app.add_flag("--raw", raw, "create raw image")->default_val(false);
    app.add_flag("--mkfs", mkfs, "mkfs after create")->default_val(false);
    app.add_option("data_file", data_file_path, "data file path")->type_name("FILEPATH")->required();
    app.add_option("index_file", index_file_path, "index file path")->type_name("FILEPATH")->required();
    app.add_option("vsize", vsize, "virtual size(GB)")->type_name("INT")->check(CLI::NonNegativeNumber)->required();
    app.add_flag("--verbose", verbose, "output debug info")->default_val(false);
    CLI11_PARSE(app, argc, argv);

    if (sparse && hybrid) {
        fprintf(stderr, "-s and --hybrid cannot be used together\n");
        return -1;
    }

    build_turboOCI = build_turboOCI || build_fastoci;

    set_log_output_level(verbose ? 0 : 1);
    photon::init(photon::INIT_EVENT_DEFAULT, photon::INIT_IO_DEFAULT);
    DEFER({photon::fini();});

    vsize *= 1024 * 1024 * 1024;
    const auto flag = O_RDWR | O_EXCL | O_CREAT;
    const auto mode = S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH;
    // The code that writes these files can drop the result of a read or a
    // write, see watch_failures.
    IFile* fdata = watch_failures(open_file(data_file_path.c_str(), flag, mode), true);
    IFile* findex = watch_failures(open_file(index_file_path.c_str(), flag, mode), true);
    IFile* file = nullptr;

    if (raw) {
        file = fdata;
        file->ftruncate(vsize);
    } else if (build_turboOCI) {
        LSMT::WarpFileArgs args(findex, fdata, nullptr);
        args.virtual_size = vsize;
        file = LSMT::create_warpfile(args, false);
    } else {
        LSMT::LayerInfo args(fdata, findex);
        args.parent_uuid.parse(parent_uuid.c_str(), parent_uuid.size());
        args.virtual_size = vsize;
        args.rw_type = sparse ? LSMT::RWType::Sparse
                              : (hybrid ? LSMT::RWType::Hybrid : LSMT::RWType::Append);
        file = LSMT::create_file_rw(args, false);
    }

    if (!file) {
        fprintf(stderr, "failed to create lsmt file object, possibly I/O error!\n");
        exit(-1);
    }

    if (mkfs) {
        // make_extfs can drop a write that the layer code refuses. No call on
        // the data file or on the index file fails then. The aligned adaptor
        // is above that file, so that each call that reaches the layer is
        // seen.
        auto watched = watch_failures(file, false);
        DEFER(delete watched);
        auto aligned = new_aligned_file_adaptor(watched, 4096, true, false);
        if (!aligned) {
            fprintf(stderr, "create aligned adaptor failed\n");
            exit(-1);
        }
        DEFER(delete aligned);
        if (make_extfs(aligned) < 0) {
            fprintf(stderr, "mkfs failed, %s\n", strerror(errno));
            exit(-1);
        }
    }

    if (file && file != fdata)
        delete file;
    // A destructor does not report a failed close.
    if (fdata->close() != 0 || findex->close() != 0) {
        fprintf(stderr, "failed to close the data file or the index file, %s\n", strerror(errno));
        exit(-1);
    }
    delete fdata;
    delete findex;
    if (io_failed()) {
        fprintf(stderr, "a read or a write of the data file or of the index file failed\n");
        exit(-1);
    }
    printf("overlaybd-create has created files SUCCESSFULLY\n");
    return 0;
}
