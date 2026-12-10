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

#include <photon/common/alog.h>
#include <photon/fs/localfs.h>
#include <photon/fs/aligned-file.h>
#include <photon/fs/virtual-file.h>
#include <photon/fs/extfs/extfs.h>
#include <photon/photon.h>
#include "../overlaybd/lsmt/file.h"
#include "../overlaybd/zfile/zfile.h"
#include "../overlaybd/tar/libtar.h"
#include "../overlaybd/gzindex/gzfile.h"
#include "../overlaybd/gzip/gz.h"
#include "../overlaybd/zstd/zstdfile.h"
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <memory>
#include <string>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include "../image_file.h"
#include "CLI11.hpp"
#include "comm_func.h"
#include "watch_failures.h"
#include "erase_free_blocks.h"
#include "sha256file.h"
#include "qcow2converter.h"


using namespace std;
using namespace photon::fs;

class FIFOFile : public VirtualReadOnlyFile {
public:
    IFile *m_fifo;

    FIFOFile(IFile *fifo): m_fifo(fifo) { }
    ~FIFOFile() { delete m_fifo; }

    ssize_t read(void *buf, size_t count) override {
        size_t left = count;
        char *pos = (char *) buf;
        LOG_DEBUG(VALUE(count));
        while (left > 0) {
            ssize_t readn = m_fifo->read(pos, left);
            if (readn < 0 || readn > (ssize_t) left) {
                LOG_ERRNO_RETURN(0, -1, "failed to read fifo", VALUE(left), VALUE(readn));
            }
            left -= (size_t) readn;
            pos += readn;
            LOG_DEBUG("fifo read", VALUE(readn));
        }
        LOG_DEBUG(VALUE(left));
        return count - left;
    }

    int fstat(struct stat *buf) override {
        return m_fifo->fstat(buf);
    }

    UNIMPLEMENTED_POINTER(IFileSystem *filesystem() override);
    UNIMPLEMENTED(off_t lseek(off_t offset, int whence) override);
    UNIMPLEMENTED(ssize_t readv(const struct iovec *iov, int iovcnt) override);
    UNIMPLEMENTED(ssize_t preadv(const struct iovec *iov, int iovcnt, off_t offset) override);
};

int main(int argc, char **argv) {
    std::string image_config_path, input_path, gz_index_path, config_path, sha256_checksum;
    string tarheader;
    bool raw = false, mkfs = false, verbose = false, qcow2 = false, extract_rootfs = true;
    bool erase_free = false;

    CLI::App app{"this is overlaybd-apply, apply OCIv1 tar layer or qcow2 image to overlaybd format"};
    app.add_flag("--raw", raw, "apply to raw image")->default_val(false);
    app.add_flag("--mkfs", mkfs, "mkfs before apply")->default_val(false);
    app.add_flag("--from_qcow2", qcow2, "convert from qcow2 image file instead of tar")->default_val(false);
    app.add_flag("--extract-rootfs,!--no-extract-rootfs", extract_rootfs,
                 "Only extract rootfs partitions (default: on). "
                 "Use --no-extract-rootfs to convert entire disk.");

    app.add_flag("--erase_free_blocks", erase_free,
                 "after the layer is applied, make the free blocks that still hold data read as zeros "
                 "(a removed file otherwise stays readable on the block device); "
                 "needs a writable layer that is not sparse")
        ->default_val(false)
        // No value can turn the flag off: `--erase_free_blocks=false` after
        // the flag would stop the erase with exit status 0. The tool takes
        // only `=true`.
        ->disable_flag_override();
    app.add_flag("--verbose", verbose, "output debug info")->default_val(false);
    app.add_option("--service_config_path", config_path, "overlaybd image service config path")->type_name("FILEPATH")->check(CLI::ExistingFile)->default_val("/etc/overlaybd/overlaybd.json");
    app.add_option("--gz_index_path", gz_index_path, "build gzip index if layer is gzip, only used with turboOCIv1")->type_name("FILEPATH");
    app.add_option("--checksum", sha256_checksum, "sha256 checksum for origin uncompressed data");
    app.add_option("input_path", input_path, "input OCIv1 tar layer path")->type_name("FILEPATH")->check(CLI::ExistingFile)->required();
    app.add_option("image_config_path", image_config_path, "overlaybd image config path")->type_name("FILEPATH")->check(CLI::ExistingFile)->required();
    CLI11_PARSE(app, argc, argv);

    set_log_output_level(verbose ? 0 : 1);
    photon::init(photon_event_engine_from_config(config_path), photon::INIT_IO_DEFAULT);
    DEFER({photon::fini();});

    ImageService *imgservice = nullptr;
    photon::fs::IFile *imgfile = nullptr;

    if (raw) {
        imgfile = open_file(image_config_path.c_str(), O_RDWR, 0644);
    } else {
        create_overlaybd(config_path, image_config_path, imgservice, imgfile);
    }
    if (imgfile == nullptr) {
        fprintf(stderr, "failed to create image file\n");
        exit(-1);
    }
    DEFER({
        delete imgfile;
        delete imgservice;
    });

    if (erase_free) {
        if (qcow2 || gz_index_path != "") {
            fprintf(stderr, "--erase_free_blocks does not work with --from_qcow2 or --gz_index_path\n");
            exit(-1);
        }
        if (!raw &&
            !erase_free_blocks_supported((LSMT::IFileRO *)((ImageFile *)imgfile)->get_base())) {
            fprintf(stderr, "--erase_free_blocks needs a writable layer that is not sparse "
                            "(create it without overlaybd-create -s)\n");
            exit(-1);
        }
    }

    if(qcow2){
        int ret = convert_qcow2_to_imgfile(input_path.c_str(), imgfile,
                                            DEFAULT_BLOCK_SIZE, verbose, extract_rootfs);
        if (ret != 0) {
            fprintf(stderr, "qcow2 conversion failed\n");
            return -1;
        }
        printf("qcow2 to overlaybd conversion done\n");
        return 0;
    }

    bool gen_turboOCI = (gz_index_path != "" );

    // The file system code can drop the result of a read or a write of the
    // image, see watch_failures. The aligned adaptor is above that file, so
    // that each call that reaches the image is seen.
    auto watched = watch_failures(imgfile, false);
    DEFER({ delete watched; });
    auto aligned_file = new_aligned_file_adaptor(watched, 4096, true, false);
    DEFER(delete aligned_file);
    auto target = create_ext4fs(aligned_file, mkfs, !gen_turboOCI);
    DEFER(delete target);

    photon::fs::IFile* src_file = nullptr;
    SHA256File* checksum_file = nullptr;
    bool compressed = false;

    auto tarf = open_file(input_path.c_str(), O_RDONLY, 0666);
    DEFER(delete tarf);

    struct stat st;
    auto ret = tarf->fstat(&st);
    if (ret) {
        LOG_ERRNO_RETURN(0, -1, "failed to stat `", input_path, VALUE(ret));
    }
    if (S_ISFIFO(st.st_mode)) {
        src_file = new FIFOFile(tarf);
    } else if (is_gzfile(tarf)) {
        if (gz_index_path != "") {
            auto res = create_gz_index(tarf, gz_index_path.c_str(), 1024*1024);
            LOG_INFO("create_gz_index ", VALUE(res));
            tarf->lseek(0, 0);
        }
        src_file = open_gzfile_adaptor(input_path.c_str());
        compressed = true;
    } else if (is_zstdfile(tarf)) {
        src_file = open_zstdfile_adaptor(tarf, /*ownership=*/false);
        compressed = true;
    } else {
        src_file = tarf;
    }

    if (!sha256_checksum.empty()) {
        src_file = checksum_file = new_sha256_file(src_file, true);
    }

    photon::fs::IFile* base_file = raw ? nullptr : ((ImageFile *)imgfile)->get_base();

    auto tar = new UnTar(src_file, target, 0, 4096, base_file, gen_turboOCI);

    if (tar->extract_all() < 0) {
        fprintf(stderr, "failed to extract\n");
        exit(-1);
    } else {
        // The tar reader stops at the end blocks of the archive. A gzip or
        // zstd file checks its last bytes only when they are read, thus a
        // file that is cut there, or that has a wrong checksum, passed.
        if (compressed && tar->drain() != 0) {
            fprintf(stderr, "failed to read the layer file to its end\n");
            exit(-1);
        }
        if (checksum_file != nullptr) {
            auto calc = checksum_file->sha256_checksum();
            if (calc != sha256_checksum) {
                fprintf(stderr, "sha256 checksum mismatch, expect: %s, got: %s\n", sha256_checksum.c_str(), calc.c_str());
                exit(-1);
            }
        }
        if (erase_free) {
            // Close the file system first, see erase_free_blocks. Its
            // destructor does not report a failed flush, and a bitmap that
            // is not on the image gives a wrong set of free blocks.
            if (target->syncfs() != 0) {
                fprintf(stderr, "failed to flush the file system before the erase, %s\n", strerror(errno));
                exit(-1);
            }
            delete target;
            target = nullptr;
            uint64_t erased_bytes = 0, records = 0;
            auto stack = raw ? nullptr : (LSMT::IFileRO *)((ImageFile *)imgfile)->get_base();
            if (erase_free_blocks(aligned_file, imgfile, stack, erased_bytes, records) != 0) {
                fprintf(stderr, "failed to erase free blocks\n");
                exit(-1);
            }
            fprintf(stdout, "erased free blocks: %llu bytes in %llu records\n",
                    (unsigned long long)erased_bytes, (unsigned long long)records);
        }
        // The destructor of the file system writes to the image too.
        delete target;
        target = nullptr;
        if (io_failed()) {
            fprintf(stderr, "a read or a write of the image failed\n");
            exit(-1);
        }
        // The destructor of the image does not report a failed close.
        if (imgfile->close() != 0) {
            fprintf(stderr, "failed to close the image, %s\n", strerror(errno));
            exit(-1);
        }
        fprintf(stdout, "overlaybd-apply done\n");
        fprintf(stderr, "%s\n",  sha256_checksum.c_str());
    }

    return 0;
}
