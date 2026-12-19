#include "test_framework.h"
#include "test_fixtures.h"

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include "inode.h"
#include "inode_data.h"
#include "utils.h"

using namespace cfs;

namespace
{
    uint64_t make_regular_inode(cfs::test::VolumeStack & stack, const uint64_t block_size = 512)
    {
        const uint64_t index = stack.allocator.allocate();
        stack.attributes.set<BlockTypeField>(index, BlockType::IndexNode);
        auto guard = stack.volume.lock(index + stack.volume.static_info_.data_table_start);
        std::memset(guard.mutable_data(), 0, guard.size());
        cfs::stat metadata{};
        metadata.st_ino = index;
        metadata.st_mode = S_IFREG | 0644;
        metadata.st_nlink = 1;
        metadata.st_uid = getuid();
        metadata.st_gid = getgid();
        metadata.st_blksize = static_cast<decltype(metadata.st_blksize)>(block_size);
        std::memcpy(guard.mutable_data(), &metadata, sizeof(metadata));
        return index;
    }

    std::vector<char> make_pattern(const std::size_t size, const unsigned seed = 0)
    {
        std::vector<char> data(size);
        for (std::size_t i = 0; i < size; ++i) data[i] = static_cast<char>((i * 131 + seed * 17) & 0xFF);
        return data;
    }
}

CFS_TEST(inode_data_write_and_read_roundtrip)
{
    cfs::test::TempVolume disk(2 * 1024 * 1024);
    cfs::test::VolumeStack stack(disk.path());
    InodeData data(make_regular_inode(stack), &stack.volume, &stack.allocator, &stack.journal, &stack.attributes);

    CFS_CHECK_EQ(data.get_stat().st_size, off_t(0));
    data.resize(6);
    CFS_CHECK_EQ(data.write("123", 3, 0), uint64_t(3));
    CFS_CHECK_EQ(data.write("456", 3, 3), uint64_t(3));
    char buffer[8]{};
    CFS_CHECK_EQ(data.read(buffer, 6, 0), uint64_t(6));
    CFS_CHECK_EQ(std::string(buffer, 6), std::string("123456"));
    CFS_CHECK_EQ(data.get_stat().st_size, off_t(6));

    // Writing past the old end is allowed and grows the inode with a zero-filled hole.
    CFS_CHECK_EQ(data.write("89", 2, 8), uint64_t(2));
    CFS_CHECK_EQ(data.get_stat().st_size, off_t(10));
    std::vector<char> all(10);
    CFS_CHECK_EQ(data.read(all.data(), all.size(), 0), uint64_t(10));
    CFS_CHECK_EQ(std::string(all.data(), 6), std::string("123456"));
    CFS_CHECK_EQ(all[6], '\0');
    CFS_CHECK_EQ(all[7], '\0');
    CFS_CHECK_EQ(std::string(all.data() + 8, 2), std::string("89"));
}

CFS_TEST(inode_data_large_and_misaligned_io)
{
    cfs::test::TempVolume disk(2 * 1024 * 1024);
    cfs::test::VolumeStack stack(disk.path());
    InodeData data(make_regular_inode(stack), &stack.volume, &stack.allocator, &stack.journal, &stack.attributes);
    auto payload = make_pattern(4000, 3);
    CFS_CHECK_EQ(data.write(payload.data(), payload.size(), 0), uint64_t(payload.size()));
    CFS_CHECK_EQ(data.get_stat().st_size, off_t(payload.size()));

    std::vector<char> restored(payload.size());
    CFS_CHECK_EQ(data.read(restored.data(), restored.size(), 0), uint64_t(payload.size()));
    CFS_CHECK(restored == payload);

    std::vector<char> slice(777);
    CFS_CHECK_EQ(data.read(slice.data(), slice.size(), 500), uint64_t(slice.size()));
    CFS_CHECK(std::equal(slice.begin(), slice.end(), payload.begin() + 500));

    const char patch[] = "crossing-a-block-boundary";
    const std::size_t patch_offset = 500;
    CFS_CHECK_EQ(data.write(patch, sizeof(patch) - 1, patch_offset), uint64_t(sizeof(patch) - 1));
    std::copy(patch, patch + sizeof(patch) - 1, payload.begin() + patch_offset);
    CFS_CHECK_EQ(data.read(restored.data(), restored.size(), 0), uint64_t(payload.size()));
    CFS_CHECK(restored == payload);
}

CFS_TEST(inode_data_sparse_regions_are_zero)
{
    cfs::test::TempVolume disk(2 * 1024 * 1024);
    cfs::test::VolumeStack stack(disk.path());
    InodeData data(make_regular_inode(stack), &stack.volume, &stack.allocator, &stack.journal, &stack.attributes);
    data.resize(3000);
    std::vector<char> content(3000, '\x7f');
    CFS_CHECK_EQ(data.read(content.data(), content.size(), 0), uint64_t(3000));
    CFS_CHECK(std::all_of(content.begin(), content.end(), [](const char c) { return c == 0; }));

    CFS_CHECK_EQ(data.write("tail", 4, 1200), uint64_t(4));
    std::vector<char> after(1204);
    CFS_CHECK_EQ(data.read(after.data(), after.size(), 0), uint64_t(1204));
    CFS_CHECK(std::all_of(after.begin(), after.begin() + 1200, [](const char c) { return c == 0; }));
    CFS_CHECK_EQ(std::string(after.data() + 1200, 4), std::string("tail"));
}

CFS_TEST(inode_data_reads_at_zero_and_eof_are_empty)
{
    cfs::test::TempVolume disk(2 * 1024 * 1024);
    cfs::test::VolumeStack stack(disk.path());
    InodeData data(make_regular_inode(stack), &stack.volume, &stack.allocator, &stack.journal, &stack.attributes);
    data.write("0123456789", 10, 0);
    char buffer[16]{};
    CFS_CHECK_EQ(data.read(buffer, 0, 0), uint64_t(0));
    CFS_CHECK_EQ(data.read(buffer, 0, 10), uint64_t(0));
    CFS_CHECK_EQ(data.read(buffer, 4, 10), uint64_t(0));
    CFS_CHECK_EQ(data.read(buffer, 4, 1000), uint64_t(0));
    CFS_CHECK_EQ(data.read(buffer, 4, 8), uint64_t(2));
    CFS_CHECK_EQ(std::string(buffer, 2), std::string("89"));
    CFS_CHECK_EQ(data.write("x", 0, 0), uint64_t(0));
    CFS_CHECK_EQ(data.write("x", 0, 10), uint64_t(0));
    CFS_CHECK_EQ(data.get_stat().st_size, off_t(10));
}

CFS_TEST(inode_data_resize_shrinks_and_regrows)
{
    cfs::test::TempVolume disk(2 * 1024 * 1024);
    cfs::test::VolumeStack stack(disk.path());
    const uint64_t index = make_regular_inode(stack);
    InodeData data(index, &stack.volume, &stack.allocator, &stack.journal, &stack.attributes);
    const auto payload = make_pattern(3000, 5);
    data.write(payload.data(), payload.size(), 0);
    CFS_CHECK_EQ(data.get_stat().st_size, off_t(3000));

    const uint64_t blocks_after_write = cfs::test::count_allocated(stack.allocator, stack.volume);
    CFS_CHECK(blocks_after_write > 2);

    data.resize(10);
    CFS_CHECK_EQ(data.get_stat().st_size, off_t(10));
    char buffer[32]{};
    CFS_CHECK_EQ(data.read(buffer, sizeof(buffer), 0), uint64_t(10));
    CFS_CHECK_EQ(std::string(buffer, 10), std::string(payload.data(), 10));
    CFS_CHECK_EQ(data.read(buffer, sizeof(buffer), 10), uint64_t(0));

    data.resize(0);
    CFS_CHECK_EQ(data.get_stat().st_size, off_t(0));
    CFS_CHECK_EQ(data.read(buffer, sizeof(buffer), 0), uint64_t(0));

    data.resize(100);
    std::vector<char> regrown(100, '\x55');
    CFS_CHECK_EQ(data.read(regrown.data(), regrown.size(), 0), uint64_t(100));
    CFS_CHECK(std::all_of(regrown.begin(), regrown.end(), [](const char c) { return c == 0; }));
}

CFS_TEST(inode_data_block_accounting_on_resize)
{
    cfs::test::TempVolume disk(2 * 1024 * 1024);
    cfs::test::VolumeStack stack(disk.path());
    const uint64_t index = make_regular_inode(stack);
    InodeData data(index, &stack.volume, &stack.allocator, &stack.journal, &stack.attributes);
    const uint64_t base_blocks = cfs::test::count_allocated(stack.allocator, stack.volume);

    data.resize(2000); // 4 data blocks + 2 pointer blocks
    CFS_CHECK_EQ(cfs::test::count_allocated(stack.allocator, stack.volume), base_blocks + 6);

    data.resize(0);
    // Shrinking releases the logical blocks; they become CoW redundancy rather than immediately disappearing.
    uint64_t live = 0;
    for (uint64_t i = 0; i < cfs::test::data_block_count(stack.volume); ++i) {
        if (stack.allocator.is_allocated(i) && stack.attributes.get<BlockTypeField>(i) != uint32_t(BlockType::CowRedundancy)) ++live;
    }
    CFS_CHECK_EQ(live, uint64_t(2)); // root inode + our inode
}

CFS_TEST(inode_data_metadata_updates_each_field)
{
    cfs::test::TempVolume disk(2 * 1024 * 1024);
    cfs::test::VolumeStack stack(disk.path());
    InodeData data(make_regular_inode(stack), &stack.volume, &stack.allocator, &stack.journal, &stack.attributes);

    data.chmod(S_IFREG | 0640);
    data.chown(1234, 5678);
    data.chdev(12);
    data.chrdev(34);
    const timespec atime{ .tv_sec = 1111, .tv_nsec = 1 };
    const timespec mtime{ .tv_sec = 2222, .tv_nsec = 2 };
    const timespec ctime{ .tv_sec = 3333, .tv_nsec = 3 };
    data.set_atime(atime);
    data.set_mtime(mtime);
    data.set_ctime(ctime);

    const cfs::stat metadata = data.get_stat();
    CFS_CHECK_EQ(metadata.st_mode, mode_t(S_IFREG | 0640));
    CFS_CHECK_EQ(metadata.st_uid, uid_t(1234));
    CFS_CHECK_EQ(metadata.st_gid, gid_t(5678));
    CFS_CHECK_EQ(metadata.st_dev, dev_t(12));
    CFS_CHECK_EQ(metadata.st_rdev, dev_t(34));
    CFS_CHECK_EQ(metadata.st_atim.tv_sec, time_t(1111));
    CFS_CHECK_EQ(metadata.st_mtim.tv_sec, time_t(2222));
    CFS_CHECK_EQ(metadata.st_ctim.tv_sec, time_t(3333));
    CFS_CHECK_EQ(metadata.st_atim.tv_nsec, long(1));
    CFS_CHECK_EQ(metadata.st_mtim.tv_nsec, long(2));
    CFS_CHECK_EQ(metadata.st_ctim.tv_nsec, long(3));
}

CFS_TEST(inode_data_multi_level_addressing)
{
    cfs::test::TempVolume disk(16 * 1024 * 1024);
    cfs::test::VolumeStack stack(disk.path());
    InodeData data(make_regular_inode(stack), &stack.volume, &stack.allocator, &stack.journal, &stack.attributes);
    const uint64_t block_size = stack.volume.static_info_.block_size;
    // 4097 data blocks require two level-1 inode indexes for block_size 512.
    const uint64_t offset = 4097ull * block_size - 1;
    const std::string marker = "END";
    CFS_CHECK_EQ(data.write(marker.data(), marker.size(), offset), uint64_t(marker.size()));
    CFS_CHECK_EQ(data.get_stat().st_size, off_t(offset + marker.size()));

    char buffer[4]{};
    CFS_CHECK_EQ(data.read(buffer, 3, offset), uint64_t(3));
    CFS_CHECK_EQ(std::string(buffer, 3), marker);

    // A byte in the second half of the address space must still be reachable.
    CFS_CHECK_EQ(data.write("M", 1, offset / 2), uint64_t(1));
    char middle{};
    CFS_CHECK_EQ(data.read(&middle, 1, offset / 2), uint64_t(1));
    CFS_CHECK_EQ(middle, 'M');
    char zero{ '\x7f' };
    CFS_CHECK_EQ(data.read(&zero, 1, offset / 2 + block_size), uint64_t(1));
    CFS_CHECK_EQ(zero, '\0');
}


CFS_TEST(inode_data_reads_at_block_boundary_eof)
{
    cfs::test::TempVolume disk(2 * 1024 * 1024);
    cfs::test::VolumeStack stack(disk.path());
    InodeData data(make_regular_inode(stack), &stack.volume, &stack.allocator, &stack.journal, &stack.attributes);
    const std::vector<char> payload(512, 'A');
    CFS_CHECK_EQ(data.write(payload.data(), payload.size(), 0), uint64_t(512));
    char probe = 'Z';
    CFS_CHECK_EQ(data.read(&probe, 1, 512), uint64_t(0));
    CFS_CHECK_EQ(data.read(&probe, 4, 512), uint64_t(0));
    CFS_CHECK_EQ(data.read(&probe, 1, 513), uint64_t(0));
    CFS_CHECK_EQ(data.write("x", 0, 512), uint64_t(0));
    CFS_CHECK_EQ(data.get_stat().st_size, off_t(512));

    CFS_CHECK_EQ(data.write("tail", 4, 512), uint64_t(4));
    CFS_CHECK_EQ(data.get_stat().st_size, off_t(516));
    char tail[4]{};
    CFS_CHECK_EQ(data.read(tail, 4, 512), uint64_t(4));
    CFS_CHECK_EQ(std::string(tail, 4), std::string("tail"));
}

CFS_TEST(inode_resize_clears_retained_tail)
{
    cfs::test::TempVolume disk(2 * 1024 * 1024);
    cfs::test::VolumeStack stack(disk.path());
    InodeData data(make_regular_inode(stack), &stack.volume, &stack.allocator, &stack.journal, &stack.attributes);
    const auto payload = make_pattern(1024, 3);
    data.write(payload.data(), payload.size(), 0);
    data.resize(513);
    data.resize(1024);
    auto actual = payload;
    CFS_CHECK_EQ(data.read(actual.data(), actual.size(), 0), actual.size());
    CFS_CHECK(std::equal(actual.begin(), actual.begin() + 513, payload.begin()));
    CFS_CHECK(std::all_of(actual.begin() + 513, actual.end(), [](char c) { return c == 0; }));
}

CFS_TEST(inode_resize_and_sparse_writes_match_byte_model)
{
    cfs::test::TempVolume disk(8 * 1024 * 1024);
    cfs::test::VolumeStack stack(disk.path());
    const auto index = make_regular_inode(stack);
    InodeData data(index, &stack.volume, &stack.allocator, &stack.journal, &stack.attributes);
    // Simulate free pages that still contain data from an earlier allocation.
    for (uint64_t i = index + 1; i <= index + 16; ++i) {
        if (stack.allocator.is_allocated(i)) continue;
        auto page = stack.volume.lock(stack.volume.static_info_.data_table_start + i);
        std::memset(page.mutable_data(), 0x55, page.size());
    }
    std::vector<char> expected;
    for (unsigned step = 0; step < 96; ++step) {
        const auto offset = (step * 997 + 513) % 4097;
        if (step % 3 == 0) {
            data.resize(offset);
            expected.resize(offset, 0);
        } else {
            const auto bytes = make_pattern(1 + step * 37 % 800, step);
            CFS_CHECK_EQ(data.write(bytes.data(), bytes.size(), offset), bytes.size());
            if (expected.size() < offset + bytes.size()) expected.resize(offset + bytes.size(), 0);
            std::copy(bytes.begin(), bytes.end(), expected.begin() + offset);
        }
        std::vector<char> actual(expected.size() + 1, 0x55);
        CFS_CHECK_EQ(data.read(actual.data(), actual.size(), 0), expected.size());
        CFS_CHECK(std::equal(expected.begin(), expected.end(), actual.begin()));
        CFS_CHECK_EQ(actual.back(), 0x55);
    }
    CFS_CHECK_THROWS(data.write("x", 1, UINT64_MAX), cfs::error::no_more_free_spaces);
    CFS_CHECK_EQ(data.get_stat().st_size, static_cast<off_t>(expected.size()));
}

CFS_TEST_MAIN()
