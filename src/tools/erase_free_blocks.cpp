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

#include "erase_free_blocks.h"
#include <photon/common/alog.h>
#include <photon/common/utility.h>
#include <photon/fs/extfs/extfs.h>
#include <ext2fs/ext2fs.h>
#include <algorithm>
#include <errno.h>

using namespace photon::fs;

#ifndef FALLOC_FL_KEEP_SIZE
#define FALLOC_FL_KEEP_SIZE 0x01
#endif
#ifndef FALLOC_FL_PUNCH_HOLE
#define FALLOC_FL_PUNCH_HOLE 0x02
#endif

namespace photon {
namespace fs {
// Defined in photon's fs/extfs/extfs_io.cpp. Photon's resize_extfs opens the
// file system through it in the same way.
extern io_manager new_io_manager(photon::fs::IFile *file);
} // namespace fs
} // namespace photon

// The value of LSMTFileType::RW (overlaybd/lsmt/file.cpp): an append or a
// hybrid writable layer.
static const int LSMT_FILE_TYPE_RW = 1;

bool erase_free_blocks_supported(LSMT::IFileRO *stack) {
    return stack != nullptr && stack->ioctl(LSMT::IFileRO::GetType) == LSMT_FILE_TYPE_RW;
}

int erase_free_blocks(IFile *fsfile, IFile *imgfile, LSMT::IFileRO *stack, uint64_t &erased_bytes,
                      uint64_t &records) {
    if (stack != nullptr && !erase_free_blocks_supported(stack)) {
        LOG_ERROR_RETURN(ENOTSUP, -1, "erase free blocks: the writable layer does not keep a "
                                      "discard as a record (a sparse layer)");
    }
    ext2_filsys fs = nullptr;
    errcode_t ret = ext2fs_open2("overlaybd-image", nullptr, EXT2_FLAG_64BITS, 0, 0,
                                 photon::fs::new_io_manager(fsfile), &fs);
    if (ret) {
        LOG_ERROR_RETURN(0, -1, "erase free blocks: ext2fs_open2 failed, ret=`", ret);
    }
    DEFER(ext2fs_close_free(&fs));
    if (EXT2FS_CLUSTER_RATIO(fs) != 1) {
        LOG_ERROR_RETURN(ENOTSUP, -1, "erase free blocks: bigalloc is not supported");
    }
    ret = ext2fs_read_block_bitmap(fs);
    if (ret) {
        LOG_ERROR_RETURN(0, -1, "erase free blocks: failed to read the block bitmap, ret=`", ret);
    }
    const uint64_t sectors_per_block = fs->blocksize / LSMT::ALIGNMENT;
    const blk64_t last = ext2fs_blocks_count(fs->super) - 1;
    blk64_t cur = fs->super->s_first_data_block;
    while (cur <= last) {
        blk64_t free_start = 0, used_start = 0;
        ret = ext2fs_find_first_zero_block_bitmap2(fs->block_map, cur, last, &free_start);
        if (ret == ENOENT)
            break; // no free block is left
        if (ret) {
            LOG_ERROR_RETURN(0, -1, "erase free blocks: bitmap search failed, ret=`", ret);
        }
        ret = ext2fs_find_first_set_block_bitmap2(fs->block_map, free_start, last, &used_start);
        if (ret == ENOENT) {
            used_start = last + 1;
        } else if (ret) {
            LOG_ERROR_RETURN(0, -1, "erase free blocks: bitmap search failed, ret=`", ret);
        }
        uint64_t begin = free_start * sectors_per_block;
        const uint64_t end = used_start * sectors_per_block;
        if (stack == nullptr) {
            if (imgfile->fallocate(FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                                   (off_t)begin * LSMT::ALIGNMENT,
                                   (off_t)(end - begin) * LSMT::ALIGNMENT) != 0) {
                LOG_ERRNO_RETURN(0, -1, "erase free blocks: discard failed at sector `, count `",
                                 begin, end - begin);
            }
            erased_bytes += (end - begin) * LSMT::ALIGNMENT;
            records++;
            begin = end;
        }
        while (begin < end) {
            LSMT::SegmentMapping mappings[128];
            auto length = (uint32_t)std::min<uint64_t>(end - begin, LSMT::Segment::MAX_LENGTH);
            LSMT::Segment s{begin, length};
            auto found = stack->index()->lookup(s, mappings, 128);
            if (found == 0) {
                begin += length;
                continue;
            }
            for (size_t i = 0; i < found; i++) {
                const auto &m = mappings[i];
                if (m.zeroed)
                    continue;
                if (imgfile->fallocate(FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                                       (off_t)m.offset * LSMT::ALIGNMENT,
                                       (off_t)m.length * LSMT::ALIGNMENT) != 0) {
                    LOG_ERRNO_RETURN(0, -1,
                                     "erase free blocks: discard failed at sector `, count `",
                                     (uint64_t)m.offset, (uint32_t)m.length);
                }
                erased_bytes += (uint64_t)m.length * LSMT::ALIGNMENT;
                records++;
            }
            begin = mappings[found - 1].end();
        }
        cur = used_start;
    }
    return 0;
}
