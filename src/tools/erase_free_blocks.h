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
#include "../overlaybd/lsmt/file.h"

// Makes the free blocks of the ext file system on `imgfile` read as zeros.
//
// A removed or replaced file only loses its bits in the block bitmap. Its
// bytes stay in the layer that wrote them, and a reader of the block device
// still gets them. For each range that the bitmap marks free and that a layer
// maps to data, this writes a zeroed record into the writable layer, which
// hides the data of the layers below. Ranges that no layer maps, or that are
// zeroed already, get no record. A raw image has no layers (`stack` is null):
// there each free range becomes a hole.
//
// The file system object on `imgfile` must be destroyed first: its buffered
// blocks and bitmaps must be on the image, and a later flush would write old
// bytes over the zeroed records. `fsfile` is the aligned adaptor on `imgfile`
// that the file system was written through; the bitmap is read through it too.
//
// Returns 0, or -1 when a step fails. `erased_bytes` and `records` get the
// bytes that now read as zeros and the number of discards.
int erase_free_blocks(photon::fs::IFile *fsfile, photon::fs::IFile *imgfile, LSMT::IFileRO *stack,
                      uint64_t &erased_bytes, uint64_t &records);

// True when the writable layer of `stack` keeps a discard as a zeroed record
// in its index file: an append or a hybrid layer. A sparse layer
// (overlaybd-create -s) keeps a discard only as a hole, and overlaybd-commit
// reads a hole as "no data in this layer".
bool erase_free_blocks_supported(LSMT::IFileRO *stack);
