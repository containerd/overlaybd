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

#include <gtest/gtest.h>
#include <fcntl.h>
#include <algorithm>
#include <cstdio>
#include <set>
#include <string>
#include <vector>
#include <sys/stat.h>
#include <photon/photon.h>
#include <photon/common/alog.h>
#include <photon/fs/aligned-file.h>
#include <photon/fs/localfs.h>
#include <photon/fs/extfs/extfs.h>
#include "../overlaybd/lsmt/file.h"
#include "../tools/erase_free_blocks.h"

using namespace photon::fs;

static const uint64_t VSIZE = 64UL << 20;
static const std::string REMOVED = "a line of the file that the upper layer removes\n";
static const std::string LIVE = "a line of the file that stays\n";
static const std::string SECOND = "a line of a small file that the second layer removes\n";
static const std::string THIRD = "a line of a small file that the third layer removes\n";

class EraseFreeBlocksTest : public ::testing::Test {
protected:
    const std::string workdir = "/tmp/erase_free_blocks_test";
    IFileSystem *lfs = nullptr;
    std::set<std::string> names;

    virtual void SetUp() override {
        ::mkdir(workdir.c_str(), 0755);
        lfs = new_localfs_adaptor(workdir.c_str());
        ASSERT_NE(nullptr, lfs);
    }
    virtual void TearDown() override {
        for (auto &name : names)
            lfs->unlink(name.c_str());
        delete lfs;
    }

    IFile *open(const std::string &name, int flags = O_RDWR | O_CREAT | O_TRUNC) {
        names.insert(name);
        return lfs->open(name.c_str(), flags, 0644);
    }

    LSMT::IFileRW *create_layer(const std::string &name, LSMT::RWType type) {
        LSMT::LayerInfo args(open(name + ".data"), open(name + ".index"));
        args.virtual_size = VSIZE;
        args.rw_type = type;
        return LSMT::create_file_rw(args, true);
    }

    // Seals the writable layer `name` as overlaybd-commit does: from its data
    // file and its index file.
    void commit_layer(const std::string &name) {
        auto layer = LSMT::open_file_rw(open(name + ".data", O_RDWR),
                                        open(name + ".index", O_RDWR), true);
        ASSERT_NE(nullptr, layer);
        auto sealed = open(name + ".commit");
        LSMT::CommitArgs args(sealed);
        EXPECT_EQ(0, layer->commit(args));
        delete sealed;
        delete layer;
    }

    static void write_file(IFileSystem *fs, const char *path, const std::string &line) {
        std::string content;
        for (int i = 0; i < 300; i++)
            content += line;
        auto file = fs->open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        ASSERT_NE(nullptr, file);
        EXPECT_EQ((ssize_t)content.size(), file->pwrite(content.data(), content.size(), 0));
        delete file;
    }

    // A file of `size` bytes of `line`.
    static void write_file(IFileSystem *fs, const std::string &path, const std::string &line,
                           size_t size) {
        std::string content;
        while (content.size() < size)
            content += line;
        content.resize(size);
        auto file = fs->open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        ASSERT_NE(nullptr, file);
        const size_t step = 1 << 20;
        for (size_t done = 0; done < size; done += step) {
            auto count = std::min(step, size - done);
            ASSERT_EQ((ssize_t)count, file->pwrite(content.data() + done, count, done));
        }
        delete file;
    }

    static std::string small_file(int number) {
        char name[16];
        snprintf(name, sizeof(name), "/s%03d", number);
        return name;
    }

    // The number of times that `text` is on the device.
    static size_t count(IFile *device, const std::string &text) {
        const size_t step = 1 << 20;
        std::string window, block(step, 0);
        size_t n = 0;
        for (uint64_t offset = 0; offset < VSIZE; offset += step) {
            EXPECT_EQ((ssize_t)step, device->pread(&block[0], step, offset));
            window += block;
            for (auto pos = window.find(text); pos != std::string::npos;
                 pos = window.find(text, pos + 1))
                n++;
            window.erase(0, window.size() - (text.size() - 1));
        }
        return n;
    }

    // Two layers. The upper layer removes a file of the lower layer, as a
    // whiteout does. After the erase the bytes of that file are not on the
    // device, also when the two sealed layers are opened again.
    void erase_in_the_upper_layer(LSMT::RWType type) {
        auto lower_rw = create_layer("lower", type);
        ASSERT_NE(nullptr, lower_rw);
        {
            auto aligned = new_aligned_file_adaptor(lower_rw, 4096, true, false);
            ASSERT_EQ(0, make_extfs(aligned));
            auto fs = new_extfs(aligned, false);
            ASSERT_NE(nullptr, fs);
            write_file(fs, "/removed", REMOVED);
            write_file(fs, "/live", LIVE);
            EXPECT_EQ(0, fs->syncfs());
            delete fs;
            delete aligned;
        }
        delete lower_rw;
        commit_layer("lower");

        auto lower = LSMT::open_file_ro(open("lower.commit", O_RDONLY), true);
        ASSERT_NE(nullptr, lower);
        auto upper = create_layer("upper", type);
        ASSERT_NE(nullptr, upper);
        auto stack = LSMT::stack_files(upper, lower, true, false);
        ASSERT_NE(nullptr, stack);
        const auto live = count(stack, LIVE);
        EXPECT_GT(live, 0u);
        {
            auto aligned = new_aligned_file_adaptor(stack, 4096, true, false);
            auto fs = new_extfs(aligned, false);
            ASSERT_NE(nullptr, fs);
            EXPECT_EQ(0, fs->unlink("/removed"));
            EXPECT_EQ(0, fs->syncfs());
            delete fs;
            // the file is not in the tree, and its bytes are still on the device
            EXPECT_GT(count(stack, REMOVED), 0u);

            uint64_t erased_bytes = 0, records = 0;
            ASSERT_EQ(0, erase_free_blocks(aligned, stack, stack, erased_bytes, records));
            EXPECT_GT(erased_bytes, 0u);
            EXPECT_GT(records, 0u);
            delete aligned;
        }
        EXPECT_EQ(0u, count(stack, REMOVED));
        EXPECT_EQ(live, count(stack, LIVE));
        delete stack;

        commit_layer("upper");
        IFile *layers[] = {open("lower.commit", O_RDONLY), open("upper.commit", O_RDONLY)};
        auto sealed = LSMT::open_files_ro(layers, 2, true);
        ASSERT_NE(nullptr, sealed);
        EXPECT_EQ(0u, count(sealed, REMOVED));
        EXPECT_EQ(live, count(sealed, LIVE));
        delete sealed;
    }

    // Removes the files `names` on `stack` as a layer of whiteouts does, and
    // erases the free blocks. Returns the bytes that the erase discarded.
    static uint64_t remove_and_erase(LSMT::IFileRW *stack,
                                     const std::vector<std::string> &names) {
        auto aligned = new_aligned_file_adaptor(stack, 4096, true, false);
        auto fs = new_extfs(aligned, false);
        EXPECT_NE(nullptr, fs);
        if (fs == nullptr)
            return 0;
        for (auto &name : names)
            EXPECT_EQ(0, fs->unlink(name.c_str()));
        EXPECT_EQ(0, fs->syncfs());
        delete fs;
        uint64_t erased_bytes = 0, records = 0;
        EXPECT_EQ(0, erase_free_blocks(aligned, stack, stack, erased_bytes, records));
        delete aligned;
        return erased_bytes;
    }

    // Three layers. The erase reads the mappings of a free range in pieces:
    // one lookup takes at most Segment::MAX_LENGTH sectors (about 8 MiB) and
    // gives at most 128 mappings. A layer also finds the zeroed records of the
    // layers below it, and must not discard their ranges again. The second
    // layer removes a file that is longer than one lookup, and each second
    // small file. The third layer removes the other small files: it finds,
    // block after block, a zeroed record of the second layer and then data of
    // the first one.
    void erase_in_three_layers(LSMT::RWType type) {
        const size_t BLOCK = 4096, LARGE = 9UL << 20;
        const int SMALL_FILES = 400;
        const uint64_t sectors = VSIZE / LSMT::ALIGNMENT;
        const uint64_t lookup_sectors = LSMT::Segment::MAX_LENGTH;
        ASSERT_GT(LARGE / LSMT::ALIGNMENT, lookup_sectors);
        std::vector<std::string> second = {"/large"}, third;

        auto lower_rw = create_layer("lower", type);
        ASSERT_NE(nullptr, lower_rw);
        {
            auto aligned = new_aligned_file_adaptor(lower_rw, 4096, true, false);
            ASSERT_EQ(0, make_extfs(aligned));
            auto fs = new_extfs(aligned, false);
            ASSERT_NE(nullptr, fs);
            write_file(fs, "/live", LIVE);
            write_file(fs, "/large", REMOVED, LARGE);
            // One block for each small file, in the sequence of the names.
            for (int i = 0; i < SMALL_FILES; i++) {
                write_file(fs, small_file(i), i % 2 == 0 ? SECOND : THIRD, BLOCK);
                (i % 2 == 0 ? second : third).push_back(small_file(i));
            }
            EXPECT_EQ(0, fs->syncfs());
            delete fs;
            delete aligned;
        }
        delete lower_rw;
        commit_layer("lower");

        // the second layer
        auto lower = LSMT::open_file_ro(open("lower.commit", O_RDONLY), true);
        ASSERT_NE(nullptr, lower);
        auto middle = LSMT::stack_files(create_layer("middle", type), lower, true, false);
        ASSERT_NE(nullptr, middle);
        const auto live = count(middle, LIVE);
        EXPECT_GT(live, 0u);
        EXPECT_GT(count(middle, REMOVED), 0u);
        EXPECT_GT(count(middle, SECOND), 0u);
        const auto third_lines = count(middle, THIRD);
        EXPECT_GT(third_lines, 0u);
        EXPECT_GE(remove_and_erase(middle, second), LARGE + SMALL_FILES / 2 * BLOCK);
        EXPECT_EQ(0u, count(middle, REMOVED));
        EXPECT_EQ(0u, count(middle, SECOND));
        EXPECT_EQ(third_lines, count(middle, THIRD));
        EXPECT_EQ(live, count(middle, LIVE));
        delete middle;
        commit_layer("middle");

        // the third layer
        IFile *below[] = {open("lower.commit", O_RDONLY), open("middle.commit", O_RDONLY)};
        auto lowers = LSMT::open_files_ro(below, 2, true);
        ASSERT_NE(nullptr, lowers);
        auto upper = LSMT::stack_files(create_layer("upper", type), lowers, true, false);
        ASSERT_NE(nullptr, upper);
        auto erased = remove_and_erase(upper, third);
        EXPECT_GE(erased, SMALL_FILES / 2 * BLOCK);
        EXPECT_LT(erased, LARGE) << "the third layer discarded again what the second layer erased";
        for (auto text : {&REMOVED, &SECOND, &THIRD})
            EXPECT_EQ(0u, count(upper, *text)) << *text;
        EXPECT_EQ(live, count(upper, LIVE));
        // The zeroed records of the second layer (tag 1) and of the third one
        // (tag 2), block after block by turns: the longest run of them is one
        // free range of the third layer with that number of mappings.
        size_t longest = 0, run = 0;
        std::vector<LSMT::SegmentMapping> mappings(16384);
        LSMT::SegmentMapping last;
        for (uint64_t begin = 0; begin < sectors;) {
            auto length = (uint32_t)std::min(sectors - begin, lookup_sectors);
            auto found = upper->index()->lookup(LSMT::Segment{begin, length}, mappings.data(),
                                                mappings.size());
            for (size_t i = 0; i < found; i++) {
                auto &m = mappings[i];
                bool one_block = m.zeroed && m.length == BLOCK / LSMT::ALIGNMENT;
                bool by_turns = run > 0 && one_block && m.offset == last.end() && m.tag != last.tag;
                run = by_turns ? run + 1 : (one_block ? 1 : 0);
                longest = std::max(longest, run);
                last = m;
            }
            begin += length;
        }
        RecordProperty("mappings_in_one_free_range", (int)longest);
        EXPECT_GT(longest, 128u) << "the blocks of the small files are not next to each other: "
                                    "no free range has more mappings than one lookup gives";
        delete upper;

        commit_layer("upper");
        IFile *layers[] = {open("lower.commit", O_RDONLY), open("middle.commit", O_RDONLY),
                           open("upper.commit", O_RDONLY)};
        auto sealed = LSMT::open_files_ro(layers, 3, true);
        ASSERT_NE(nullptr, sealed);
        for (auto text : {&REMOVED, &SECOND, &THIRD})
            EXPECT_EQ(0u, count(sealed, *text)) << *text;
        EXPECT_EQ(live, count(sealed, LIVE));
        delete sealed;
    }
};

TEST_F(EraseFreeBlocksTest, append_layers) {
    erase_in_the_upper_layer(LSMT::RWType::Append);
}

TEST_F(EraseFreeBlocksTest, hybrid_layers) {
    erase_in_the_upper_layer(LSMT::RWType::Hybrid);
}

TEST_F(EraseFreeBlocksTest, large_file_and_many_mappings_in_three_append_layers) {
    erase_in_three_layers(LSMT::RWType::Append);
}

TEST_F(EraseFreeBlocksTest, large_file_and_many_mappings_in_three_hybrid_layers) {
    erase_in_three_layers(LSMT::RWType::Hybrid);
}

// A sparse layer keeps a discard only as a hole, and a commit reads a hole as
// "no data in this layer": the bytes of the layers below come back.
TEST_F(EraseFreeBlocksTest, sparse_layer_is_refused) {
    auto sparse = create_layer("sparse", LSMT::RWType::Sparse);
    ASSERT_NE(nullptr, sparse);
    EXPECT_FALSE(erase_free_blocks_supported(sparse));
    uint64_t erased_bytes = 0, records = 0;
    EXPECT_EQ(-1, erase_free_blocks(sparse, sparse, sparse, erased_bytes, records));
    delete sparse;
}

// A raw image has no layers. Each free range becomes a hole in the file.
TEST_F(EraseFreeBlocksTest, raw_image) {
    auto image = open("raw.img");
    ASSERT_NE(nullptr, image);
    ASSERT_EQ(0, image->ftruncate(VSIZE));
    auto aligned = new_aligned_file_adaptor(image, 4096, true, false);
    ASSERT_EQ(0, make_extfs(aligned));
    auto fs = new_extfs(aligned, false);
    ASSERT_NE(nullptr, fs);
    write_file(fs, "/removed", REMOVED);
    write_file(fs, "/live", LIVE);
    EXPECT_EQ(0, fs->unlink("/removed"));
    EXPECT_EQ(0, fs->syncfs());
    delete fs;
    EXPECT_GT(count(image, REMOVED), 0u);
    const auto live = count(image, LIVE);
    EXPECT_GT(live, 0u);

    uint64_t erased_bytes = 0, records = 0;
    ASSERT_EQ(0, erase_free_blocks(aligned, image, nullptr, erased_bytes, records));
    EXPECT_EQ(0u, count(image, REMOVED));
    EXPECT_EQ(live, count(image, LIVE));
    delete aligned;
    delete image;
}

int main(int argc, char **argv) {
    ::testing::InitGoogleTest(&argc, argv);
    photon::init(photon::INIT_EVENT_DEFAULT, photon::INIT_IO_DEFAULT);
    set_log_output_level(1);
    auto ret = RUN_ALL_TESTS();
    photon::fini();
    return ret;
}
