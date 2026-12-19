#include "test_framework.h"
#include "test_fixtures.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <fstream>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "args.h"
#include "bitmap.h"
#include "block_allocator.h"
#include "block_attribute_table.h"
#include "block_bitmap.h"
#include "cfs_format.h"
#include "error.h"
#include "format.h"
#include "journal.h"
#include "path.h"
#include "utils.h"
#include "volume.h"

using namespace cfs;

namespace
{
    class HeapBitmap : public Bitmap
    {
        std::vector<uint8_t> storage_;

    public:
        explicit HeapBitmap(const uint64_t bits)
        {
            init_data_array = [this](const uint64_t bytes) -> bool {
                storage_.assign(bytes, 0);
                data_array_ = storage_.data();
                return true;
            };
            init(bits);
        }
    };

    class FailingBitmap : public Bitmap
    {
    public:
        FailingBitmap()
        {
            init_data_array = [](const uint64_t) -> bool { return false; };
        }

        void initialise(const uint64_t bits) { init(bits); }
    };

    Superblock read_raw_superblock(const std::string & path, const std::streamoff offset = 0)
    {
        std::ifstream stream(path, std::ios::binary);
        if (!stream) throw std::runtime_error("cannot open volume image for reading");
        stream.seekg(offset);
        Superblock superblock{};
        stream.read(reinterpret_cast<char *>(&superblock), sizeof(superblock));
        if (!stream) throw std::runtime_error("cannot read superblock");
        return superblock;
    }
}

// ───────────────────────────────── Bitmap ─────────────────────────────────

CFS_TEST(bitmap_roundtrip_and_bounds)
{
    HeapBitmap bitmap(37);
    CFS_CHECK_EQ(bitmap.size_bits(), uint64_t(37));
    CFS_CHECK_EQ(bitmap.size_bytes(), uint64_t((37 + 7) / 8));

    for (uint64_t i = 0; i < 37; ++i) CFS_CHECK(!bitmap.get_bit(i));
    for (uint64_t i = 0; i < 37; i += 3) bitmap.set_bit(i, true);
    for (uint64_t i = 0; i < 37; ++i) CFS_CHECK_EQ(bitmap.get_bit(i), (i % 3) == 0);

    bitmap.set_bit(1, true);
    bitmap.set_bit(1, false);
    CFS_CHECK(!bitmap.get_bit(1));

    CFS_CHECK_THROWS(bitmap.get_bit(37), cfs::error::assertion_failed);
    CFS_CHECK_THROWS(bitmap.set_bit(37, true), cfs::error::assertion_failed);
}

CFS_TEST(bitmap_failed_backing_store_throws)
{
    FailingBitmap bitmap;
    CFS_CHECK_THROWS(bitmap.initialise(64), cfs::error::assertion_failed);
}

CFS_TEST(bitmap_concurrent_disjoint_updates)
{
    constexpr uint64_t bits = 800;
    HeapBitmap bitmap(bits);
    std::vector<std::thread> threads;
    for (uint64_t t = 0; t < 4; ++t) {
        threads.emplace_back([&bitmap, t] {
            for (uint64_t i = t; i < bits; i += 4) bitmap.set_bit(i, true);
        });
    }
    for (auto & thread : threads) thread.join();

    for (uint64_t i = 0; i < bits; ++i) CFS_CHECK(bitmap.get_bit(i));
    for (uint64_t i = 0; i < bits; i += 2) bitmap.set_bit(i, false);
    for (uint64_t i = 0; i < bits; ++i) CFS_CHECK_EQ(bitmap.get_bit(i), i % 2 == 1);
}

// ───────────────────────────────── Utilities ──────────────────────────────

CFS_TEST(utils_count_cells)
{
    using cfs::utils::arithmetic::count_cell_with_cell_size;
    CFS_CHECK_EQ(count_cell_with_cell_size(8, 0), uint64_t(0));
    CFS_CHECK_EQ(count_cell_with_cell_size(8, 1), uint64_t(1));
    CFS_CHECK_EQ(count_cell_with_cell_size(8, 8), uint64_t(1));
    CFS_CHECK_EQ(count_cell_with_cell_size(8, 9), uint64_t(2));
    CFS_CHECK_EQ(count_cell_with_cell_size(4096, 4097), uint64_t(2));
    CFS_CHECK_THROWS(count_cell_with_cell_size(0, 1), cfs::error::assertion_failed);
}

CFS_TEST(utils_hashes_are_stable_and_different)
{
    const std::vector<uint8_t> a{ 1, 2, 3, 4, 5, 6, 7, 8 };
    const std::vector<uint8_t> b{ 1, 2, 3, 4, 5, 6, 7, 9 };
    CFS_CHECK_EQ(cfs::utils::arithmetic::hash64(a.data(), a.size()),
                 cfs::utils::arithmetic::hash64(a.data(), a.size()));
    CFS_CHECK(cfs::utils::arithmetic::hash64(a.data(), a.size()) !=
              cfs::utils::arithmetic::hash64(b.data(), b.size()));
    CFS_CHECK(cfs::utils::arithmetic::hash5(a.data(), a.size()) < 32);
    CFS_CHECK_EQ(cfs::utils::arithmetic::hash5(a.data(), a.size()),
                 cfs::utils::arithmetic::hash5(a.data(), a.size()));
    CFS_CHECK(cfs::utils::arithmetic::hash5(a.data(), a.size()) !=
              cfs::utils::arithmetic::hash5(b.data(), b.size()));
}

CFS_TEST(utils_compression_roundtrip)
{
    for (const std::size_t size : { std::size_t(0), std::size_t(1), std::size_t(4096), std::size_t(1 << 18) }) {
        std::vector<uint8_t> original(size);
        for (std::size_t i = 0; i < size; ++i) original[i] = static_cast<uint8_t>((i * 31) & 0xFF);
        const auto compressed = cfs::utils::arithmetic::compress(original);
        const auto restored = cfs::utils::arithmetic::decompress(compressed);
        CFS_CHECK_EQ(restored.size(), original.size());
        CFS_CHECK(restored == original);
    }
    CFS_CHECK(cfs::utils::arithmetic::decompress({}).empty());
}

CFS_TEST(utils_string_and_path_helpers)
{
    std::string text = "a-b-a--";
    CFS_CHECK_EQ(cfs::utils::replace_all(text, "a", "X"), std::string("X-b-X--"));
    std::string text2 = "abc";
    CFS_CHECK_EQ(cfs::utils::replace_all(text2, "", "X"), std::string("abc"));
    CFS_CHECK((cfs::utils::splitString("a b  c") == std::vector<std::string>{ "a", "b", "", "c" }));

    CFS_CHECK((cfs::path::split("/a/b//c/") == std::vector<std::string>{ "a", "b", "c" }));
    CFS_CHECK((cfs::path::split("/a b/ c\t") == std::vector<std::string>{ "a b", " c\t" }));
    CFS_CHECK(cfs::path::split("/").empty());
    CFS_CHECK_EQ(cfs::path::normalize("/a/b", "../c"), std::string("/a/c"));
    CFS_CHECK_EQ(cfs::path::normalize("/a/b", "./c//d/"), std::string("/a/b/c/d/"));
    CFS_CHECK_EQ(cfs::path::normalize("/a/b", "/x/./y/../z"), std::string("/x/z"));
}

// ───────────────────────────────── Argument parser ────────────────────────

CFS_TEST(args_parse_short_and_long_options)
{
    using namespace cfs::utils;
    const OptionSpecList spec = {
        { .short_name = 'h', .long_name = "help", .argument_required = false, .description = "help" },
        { .short_name = 'p', .long_name = "path", .argument_required = true,  .description = "path" },
        { .short_name = 'c', .long_name = "",     .argument_required = true,  .description = "command" },
    };
    const OptionSpecs specs(spec);
    char arg0[] = "cfs";
    char arg1[] = "--path";
    char arg2[] = "/tmp/volume.img";
    char arg3[] = "-c";
    char arg4[] = "ls /";
    char arg5[] = "-h";
    char * argv[] = { arg0, arg1, arg2, arg3, arg4, arg5 };
    ArgumentParser parser(6, argv, specs);
    const ParsedOptions parsed = parser.parse();

    CFS_CHECK(parsed.contains('h'));
    CFS_CHECK(parsed.contains("help"));
    CFS_CHECK(parsed.contains("path"));
    CFS_CHECK_EQ(parsed["path"], std::string("/tmp/volume.img"));
    CFS_CHECK_EQ(parsed['c'], std::string("ls /"));
    CFS_CHECK(!parsed.contains('r'));
    CFS_CHECK_THROWS(parsed.at('r'), cfs::error::no_such_argument);
}

CFS_TEST(args_reject_unknown_and_missing_value)
{
    using namespace cfs::utils;
    const OptionSpecList spec = {
        { .short_name = 'p', .long_name = "path", .argument_required = true, .description = "path" },
    };
    const OptionSpecs specs(spec);
    {
        char arg0[] = "cfs";
        char arg1[] = "-x";
        char * argv[] = { arg0, arg1 };
        CFS_CHECK_THROWS(ArgumentParser(2, argv, specs), cfs::error::no_such_argument);
    }
    {
        char arg0[] = "cfs";
        char arg1[] = "--path";
        char * argv[] = { arg0, arg1 };
        CFS_CHECK_THROWS(ArgumentParser(2, argv, specs), cfs::error::argument_parser_exception);
    }
}

// ───────────────────────────────── Journal ────────────────────────────────

CFS_TEST(journal_pushes_and_verifies_records)
{
    cfs::test::TempVolume disk(2 * 1024 * 1024);
    cfs::test::VolumeStack stack(disk.path());
    const auto actions_before = stack.journal.dump_actions();
    stack.journal.push_action(GlobalTransaction, GlobalTransaction_AllocateBlock, 11, 22, 33, 44);
    const auto actions = stack.journal.dump_actions();
    CFS_CHECK_EQ(actions.size(), actions_before.size() + 1);
    const auto & record = actions.back();
    CFS_CHECK_EQ(record.cfs_magic, cfs_magic_number);
    CFS_CHECK_EQ(record.action_data.action_plain.action, uint64_t(GlobalTransaction));
    CFS_CHECK_EQ(record.action_data.action_plain.action_param0, uint64_t(GlobalTransaction_AllocateBlock));
    CFS_CHECK_EQ(record.action_data.action_plain.action_param1, uint64_t(11));
    CFS_CHECK_EQ(record.action_data.action_plain.action_param4, uint64_t(44));
    CFS_CHECK_EQ(record.action_param_crc64,
                 cfs::utils::arithmetic::hash64(reinterpret_cast<const uint8_t *>(&record.action_data),
                                                 sizeof(record.action_data)));
}

CFS_TEST(journal_ring_wraps_and_keeps_newest_records)
{
    cfs::test::TempVolume disk(2 * 1024 * 1024);
    cfs::test::VolumeStack stack(disk.path());
    const auto & info = stack.volume.static_info_;
    const uint64_t capacity = (info.journal_end - info.journal_start) * info.block_size - 2 * sizeof(JournalHeader);
    const uint64_t records = capacity / sizeof(JournalRecord);
    CFS_CHECK(records > 8);

    const uint64_t total = records * 2 + 17;
    std::vector<uint64_t> expected;
    for (uint64_t i = 0; i < total; ++i) {
        const uint64_t action = 0x100000 + i;
        stack.journal.push_action(action, i, 0, 0, 0, 0);
        expected.push_back(action);
        if (expected.size() > records) expected.erase(expected.begin());
    }

    const auto actions = stack.journal.dump_actions();
    CFS_CHECK_EQ(actions.size(), records);
    CFS_CHECK_EQ(actions.size(), expected.size());
    for (std::size_t i = 0; i < std::min(actions.size(), expected.size()); ++i) {
        CFS_CHECK_EQ(actions[i].action_data.action_plain.action, expected[i]);
        CFS_CHECK_EQ(actions[i].action_data.action_plain.action_param0, expected[i] - 0x100000);
    }
}

CFS_TEST(journal_transaction_records_completion_and_failure)
{
    cfs::test::TempVolume disk(2 * 1024 * 1024);
    cfs::test::VolumeStack stack(disk.path());

    {
        bool success = false;
        CFS_TRANSACTION(&stack.journal, success, GlobalTransaction_AllocateBlock);
        success = true;
    }
    {
        bool success = true;
        CFS_TRANSACTION(&stack.journal, success, GlobalTransaction_DeallocateBlock, 42);
        success = false;
    }

    const auto actions = stack.journal.dump_actions();
    const std::size_t base = actions.size() - 4;
    CFS_CHECK_EQ(actions[base + 0].action_data.action_plain.action_param0, uint64_t(GlobalTransaction_AllocateBlock));
    CFS_CHECK_EQ(actions[base + 1].action_data.action_plain.action_param0, uint64_t(GlobalTransaction_AllocateBlock_Completed));
    CFS_CHECK_EQ(actions[base + 2].action_data.action_plain.action_param0, uint64_t(GlobalTransaction_DeallocateBlock));
    CFS_CHECK_EQ(actions[base + 2].action_data.action_plain.action_param1, uint64_t(42));
    CFS_CHECK_EQ(actions[base + 3].action_data.action_plain.action_param0, uint64_t(GlobalTransaction_DeallocateBlock_Failed));
    CFS_CHECK_EQ(actions[base + 3].action_data.action_plain.action_param1, uint64_t(42));
}

// ───────────────────────────── Block attributes ───────────────────────────

CFS_TEST(attributes_fresh_root_and_fields)
{
    cfs::test::TempVolume disk(1024 * 1024);
    cfs::test::VolumeStack stack(disk.path());
    const BlockAttribute root = stack.attributes.get(0);
    CFS_CHECK_EQ(root.block_status, uint32_t(BlockStatus::Available));
    CFS_CHECK_EQ(root.block_type, uint32_t(BlockType::IndexNode));
    {
        auto root_data = stack.volume.lock(stack.volume.static_info_.data_table_start);
        CFS_CHECK_EQ(root.block_checksum, uint32_t(cfs::utils::arithmetic::hash22(
            reinterpret_cast<const uint8_t *>(root_data.data()), root_data.size())));
    }

    stack.attributes.clear(5);
    stack.attributes.set<BlockStatusField>(5, BlockStatus::SnapshotEntryPoint);
    stack.attributes.set<BlockTypeField>(5, BlockType::PointerBlock);
    stack.attributes.set<BlockTypeCowField>(5, BlockType::IndexNode);
    stack.attributes.set<OomScanCountField>(5, 9);
    stack.attributes.set<BlockChecksumField>(5, 17);
    const BlockAttribute attr = stack.attributes.get(5);
    CFS_CHECK_EQ(attr.block_status, uint32_t(BlockStatus::SnapshotEntryPoint));
    CFS_CHECK_EQ(attr.block_type, uint32_t(BlockType::PointerBlock));
    CFS_CHECK_EQ(attr.block_type_cow, uint32_t(BlockType::IndexNode));
    CFS_CHECK_EQ(attr.allocation_oom_scan_per_refresh_count, uint32_t(9));
    CFS_CHECK_EQ(attr.block_checksum, uint32_t(17));

    stack.attributes.set<BlockChecksumField>(5, 0x2AAAAAu);
    CFS_CHECK_EQ(stack.attributes.get<BlockChecksumField>(5), uint32_t(0x2AAAAAu));
    CFS_CHECK_EQ(stack.attributes.get(5).block_checksum, uint32_t(0x2AAAAAu));

    stack.attributes.move<BlockTypeField, BlockTypeCowField>(5);
    CFS_CHECK_EQ(stack.attributes.get<BlockTypeCowField>(5), uint32_t(BlockType::PointerBlock));
}

CFS_TEST(attributes_increment_decrement_limits)
{
    cfs::test::TempVolume disk(1024 * 1024);
    cfs::test::VolumeStack stack(disk.path());

    stack.attributes.set<OomScanCountField>(7, 12);
    stack.attributes.inc<OomScanCountField>(7, 5);
    CFS_CHECK_EQ(stack.attributes.get<OomScanCountField>(7), uint32_t(12));
    stack.attributes.dec<OomScanCountField>(7, 100);
    CFS_CHECK_EQ(stack.attributes.get<OomScanCountField>(7), uint32_t(0));
}

CFS_TEST(attributes_dump_matches_get)
{
    cfs::test::TempVolume disk(1024 * 1024);
    cfs::test::VolumeStack stack(disk.path());
    stack.attributes.set<BlockChecksumField>(7, 21);

    const auto bytes = stack.attributes.dump();
    CFS_CHECK_EQ(bytes.size(), cfs::test::data_block_count(stack.volume) * sizeof(uint32_t));
    bool any_non_zero = false;
    for (uint64_t i = 0; i < cfs::test::data_block_count(stack.volume); ++i) {
        uint32_t raw = 0;
        std::memcpy(&raw, bytes.data() + i * sizeof(uint32_t), sizeof(raw));
        BlockAttribute attr{};
        std::memcpy(&attr, &raw, sizeof(attr));
        if (raw != 0) any_non_zero = true;
        const BlockAttribute expected = stack.attributes.get(i);
        CFS_CHECK_EQ(attr.block_type, expected.block_type);
        CFS_CHECK_EQ(attr.block_checksum, expected.block_checksum);
    }
    CFS_CHECK(any_non_zero);
}

CFS_TEST(attributes_concurrent_disjoint_updates)
{
    cfs::test::TempVolume disk(1024 * 1024);
    cfs::test::VolumeStack stack(disk.path());
    const uint64_t limit = std::min<uint64_t>(cfs::test::data_block_count(stack.volume), 256);
    std::vector<std::thread> threads;
    for (uint64_t t = 0; t < 4; ++t) {
        threads.emplace_back([&stack, t, limit] {
            for (uint64_t i = t; i < limit; i += 4) {
                const auto value = static_cast<uint32_t>(1000 + i);
                stack.attributes.set<BlockChecksumField>(i, value);
                CFS_CHECK_EQ(stack.attributes.get<BlockChecksumField>(i), value);
            }
        });
    }
    for (auto & thread : threads) thread.join();
    for (uint64_t i = 0; i < limit; ++i) {
        CFS_CHECK_EQ(stack.attributes.get<BlockChecksumField>(i), uint32_t(1000 + i));
    }
}

// ───────────────────────────── Mirrored bitmap ────────────────────────────

CFS_TEST(bitmap_mirror_roundtrip_and_persistence)
{
    cfs::test::TempVolume disk(2 * 1024 * 1024);
    {
        cfs::test::VolumeStack stack(disk.path());
        CFS_CHECK(stack.bitmap.get_bit(0));
        CFS_CHECK(!stack.bitmap.get_bit(1));
        CFS_CHECK_EQ(stack.bitmap.dump().size(),
                     (cfs::test::data_block_count(stack.volume) + 7) / 8);
        stack.bitmap.set_bit(10, true);
        stack.bitmap.set_bit(11, true);
        stack.bitmap.set_bit(10, false);
        CFS_CHECK(!stack.bitmap.get_bit(10));
        CFS_CHECK(stack.bitmap.get_bit(11));
        CFS_CHECK_THROWS(stack.bitmap.get_bit(cfs::test::data_block_count(stack.volume)),
                         cfs::error::assertion_failed);
    }
    {
        cfs::test::VolumeStack stack(disk.path());
        CFS_CHECK(stack.bitmap.get_bit(11));
        CFS_CHECK(!stack.bitmap.get_bit(10));
    }
}

CFS_TEST(bitmap_mirror_detects_inconsistent_copies)
{
    cfs::test::TempVolume disk(1024 * 1024);
    cfs::test::VolumeStack stack(disk.path());
    const uint64_t index = 5;
    {
        const auto & info = stack.volume.static_info_;
        auto guard = stack.volume.lock(info.data_bitmap_backup_start + index / (info.block_size * 8));
        auto * byte = reinterpret_cast<uint8_t *>(guard.mutable_data()) + (index / 8) % info.block_size;
        *byte ^= static_cast<uint8_t>(1u << (index % 8));
    }
    CFS_CHECK_THROWS(stack.bitmap.get_bit(index), cfs::error::filesystem_head_corrupt_and_unable_to_recover);
    const auto actions = stack.journal.dump_actions();
    CFS_CHECK(!actions.empty());
    CFS_CHECK_EQ(actions.back().action_data.action_plain.action, uint64_t(CorruptionDetected));
}

CFS_TEST(bitmap_mirror_concurrent_disjoint_updates)
{
    cfs::test::TempVolume disk(2 * 1024 * 1024);
    cfs::test::VolumeStack stack(disk.path());
    std::vector<std::thread> threads;
    for (uint64_t t = 0; t < 4; ++t) {
        threads.emplace_back([&stack, t] {
            for (uint64_t i = 100 + t; i < 500; i += 4) stack.bitmap.set_bit(i, true);
        });
    }
    for (auto & thread : threads) thread.join();
    for (uint64_t i = 100; i < 500; ++i) CFS_CHECK(stack.bitmap.get_bit(i));
}

// ───────────────────────────── Block allocator ────────────────────────────

CFS_TEST(allocator_allocates_distinct_unused_blocks)
{
    cfs::test::TempVolume disk(2 * 1024 * 1024);
    cfs::test::VolumeStack stack(disk.path());
    const auto count = cfs::test::data_block_count(stack.volume);
    const uint64_t first = stack.allocator.allocate();
    const uint64_t second = stack.allocator.allocate();
    CFS_CHECK(first < count);
    CFS_CHECK(second < count);
    CFS_CHECK(first != 0);
    CFS_CHECK(first != second);
    CFS_CHECK(stack.allocator.is_allocated(first));
    CFS_CHECK(stack.allocator.is_allocated(second));
    CFS_CHECK_EQ(stack.allocator.dump_bitmap().size(), (count + 7) / 8);
    CFS_CHECK_EQ(stack.attributes.get<BlockChecksumField>(first), uint32_t(0));
}

CFS_TEST(allocator_reports_exhaustion)
{
    cfs::test::TempVolume disk(1024 * 1024);
    cfs::test::VolumeStack stack(disk.path());
    const auto count = cfs::test::data_block_count(stack.volume);
    uint64_t allocated = 0;
    bool threw = false;
    try {
        for (;;) {
            const uint64_t block = stack.allocator.allocate();
            // Mark it as used storage so the out-of-space scan does not reclaim it.
            stack.attributes.set<BlockTypeField>(block, BlockType::StorageBlock);
            ++allocated;
            if (allocated > count) break;
        }
    } catch (const cfs::error::no_more_free_spaces &) {
        threw = true;
    }
    CFS_CHECK(threw);
    CFS_CHECK_EQ(allocated + 1, count); // block 0 belongs to the root inode
}

CFS_TEST(allocator_deallocate_marks_unfrozen_block_recyclable)
{
    cfs::test::TempVolume disk(2 * 1024 * 1024);
    cfs::test::VolumeStack stack(disk.path());
    const uint64_t block = stack.allocator.allocate();
    stack.attributes.set<BlockTypeField>(block, BlockType::StorageBlock);
    stack.allocator.deallocate(block);
    CFS_CHECK_EQ(stack.attributes.get<BlockTypeField>(block), uint32_t(BlockType::CowRedundancy));
    CFS_CHECK_EQ(stack.attributes.get<BlockTypeCowField>(block), uint32_t(BlockType::StorageBlock));

    // A block frozen by a snapshot is not made recyclable by an active reference drop.
    stack.attributes.set<BlockTypeField>(block, BlockType::StorageBlock);
    stack.attributes.set<BlockStatusField>(block, BlockStatus::SnapshotBlock);
    stack.allocator.deallocate(block);
    CFS_CHECK_EQ(stack.attributes.get<BlockTypeField>(block), uint32_t(BlockType::StorageBlock));
}

CFS_TEST(allocator_concurrent_allocations_are_unique)
{
    cfs::test::TempVolume disk(4 * 1024 * 1024);
    cfs::test::VolumeStack stack(disk.path());
    constexpr int thread_count = 4;
    constexpr int per_thread = 60;
    std::vector<std::vector<uint64_t>> per_thread_blocks(thread_count);
    std::vector<std::thread> threads;
    for (int t = 0; t < thread_count; ++t) {
        threads.emplace_back([&stack, t, &per_thread_blocks] {
            for (int i = 0; i < per_thread; ++i) {
                const uint64_t block = stack.allocator.allocate();
                stack.attributes.set<BlockTypeField>(block, BlockType::StorageBlock);
                per_thread_blocks[t].push_back(block);
            }
        });
    }
    for (auto & thread : threads) thread.join();

    std::set<uint64_t> unique_blocks;
    for (const auto & blocks : per_thread_blocks) unique_blocks.insert(blocks.begin(), blocks.end());
    CFS_CHECK_EQ(unique_blocks.size(), std::size_t(thread_count * per_thread));
    CFS_CHECK_EQ(cfs::test::count_allocated(stack.allocator, stack.volume),
                 uint64_t(1 + thread_count * per_thread));
}

// ───────────────────────────── Format / Volume ────────────────────────────

CFS_TEST(format_superblock_is_self_consistent)
{
    cfs::test::TempVolume disk(2 * 1024 * 1024, 512, "unit-test");
    const Superblock raw = read_raw_superblock(disk.path());
    CFS_CHECK_EQ(raw.magic, cfs_magic_number);
    CFS_CHECK_EQ(raw.format_version, cfs_disk_format_version);
    CFS_CHECK_EQ(raw.header_size, cfs_header_size);
    CFS_CHECK_EQ(raw.checksum, cfs::superblock_checksum(raw));
    {
        Superblock unsealed = raw;
        unsealed.checksum = 0;
        CFS_CHECK_EQ(raw.checksum, cfs::utils::arithmetic::hash64(
            reinterpret_cast<const uint8_t *>(&unsealed), sizeof(unsealed)));
    }
    CFS_CHECK_EQ(std::string(raw.static_info.label), std::string("unit-test"));
    CFS_CHECK_EQ(raw.static_info.block_size, uint64_t(512));
    CFS_CHECK_EQ(raw.static_info.blocks, uint64_t(2 * 1024 * 1024 / 512));

    const auto & info = raw.static_info;
    CFS_CHECK_EQ(info.data_bitmap_start, cfs_header_copies_per_side);
    CFS_CHECK(info.data_bitmap_start < info.data_bitmap_end);
    CFS_CHECK_EQ(info.data_bitmap_end, info.data_bitmap_backup_start);
    CFS_CHECK_EQ(info.data_bitmap_backup_end, info.data_block_attribute_table_start);
    CFS_CHECK_EQ(info.data_block_attribute_table_end, info.data_table_start);
    CFS_CHECK_EQ(info.data_table_end, info.journal_start);
    CFS_CHECK_EQ(info.journal_end, info.blocks - cfs_header_copies_per_side);
    CFS_CHECK(info.data_table_end - info.data_table_start > 0);

    for (uint64_t i = 0; i < cfs_header_copies; ++i) {
        const uint64_t block = i < cfs_header_copies_per_side
            ? i
            : info.blocks - cfs_header_copies_per_side + (i - cfs_header_copies_per_side);
        const Superblock copy = read_raw_superblock(disk.path(), static_cast<std::streamoff>(block * info.block_size));
        CFS_CHECK_EQ(copy.magic, cfs_magic_number);
        CFS_CHECK_EQ(copy.checksum, raw.checksum);
        CFS_CHECK_EQ(std::memcmp(&copy, &raw, sizeof(raw)), 0);
    }

    cfs::test::VolumeStack stack(disk.path());
    CFS_CHECK_EQ(stack.volume.static_info_.block_size, uint64_t(512));
    CFS_CHECK_EQ(stack.volume.header.get_info<RootInodePointerField>(), uint64_t(0));
}

CFS_TEST(volume_header_majority_vote_and_repair)
{
    cfs::test::TempVolume disk(1024 * 1024);
    const Superblock raw = read_raw_superblock(disk.path());
    const auto block_size = raw.static_info.block_size;
    const auto blocks = raw.static_info.blocks;

    auto corrupt_byte = [&](const uint64_t byte_offset) {
        std::fstream stream(disk.path(), std::ios::in | std::ios::out | std::ios::binary);
        stream.seekp(static_cast<std::streamoff>(byte_offset));
        const char bad = static_cast<char>(0x7f);
        stream.write(&bad, 1);
    };

    // One bad copy is outvoted by seven good copies and repaired on mount.
    corrupt_byte(block_size);
    {
        cfs::MmapVolume volume(disk.path());
        CFS_CHECK_EQ(volume.static_info_.block_size, block_size);
        CFS_CHECK_EQ(volume.static_info_.blocks, blocks);
        const Superblock first = read_raw_superblock(disk.path());
        for (uint64_t i = 0; i < cfs_header_copies; ++i) {
            const uint64_t block = i < cfs_header_copies_per_side
                ? i
                : blocks - cfs_header_copies_per_side + (i - cfs_header_copies_per_side);
            const Superblock copy = read_raw_superblock(disk.path(), static_cast<std::streamoff>(block * block_size));
            CFS_CHECK_EQ(copy.checksum, cfs::superblock_checksum(copy));
            CFS_CHECK_EQ(std::memcmp(&copy, &first, sizeof(Superblock)), 0);
        }
    }

    // Four valid copies are not a majority of eight: refuse instead of guessing.
    for (uint64_t block = 0; block < cfs_header_copies_per_side; ++block) {
        corrupt_byte(block * block_size);
    }
    CFS_CHECK_THROWS(cfs::MmapVolume(disk.path()), cfs::error::filesystem_head_corrupt_and_unable_to_recover);
}

CFS_TEST(format_rejects_invalid_block_sizes)
{
    CFS_CHECK_THROWS(cfs::test::TempVolume(2 * 1024 * 1024, 513), cfs::error::invalid_argument);
    CFS_CHECK_THROWS(cfs::test::TempVolume(2 * 1024 * 1024, 0), cfs::error::invalid_argument);
}

CFS_TEST(volume_sets_and_clears_clean_flag)
{
    cfs::test::TempVolume disk(1024 * 1024);
    {
        auto raw = read_raw_superblock(disk.path());
        CFS_CHECK(raw.runtime_info.flags.clean == 1);
    }
    {
        cfs::MmapVolume volume(disk.path());
        const auto raw = read_raw_superblock(disk.path());
        CFS_CHECK(raw.runtime_info.flags.clean == 0);
    }
    {
        const auto raw = read_raw_superblock(disk.path());
        CFS_CHECK(raw.runtime_info.flags.clean == 1);
    }
}

CFS_TEST(volume_rejects_invalid_images)
{
    cfs::test::TempDirectory directory;
    {
        const std::string small = directory.path() + "/small.img";
        std::ofstream stream(small, std::ios::binary);
        stream << "not a filesystem";
    }
    CFS_CHECK_THROWS(cfs::MmapVolume(directory.path() + "/small.img"),
                     cfs::error::cannot_even_read_cfs_header_in_that_small_tiny_file);
    {
        const std::string zero = directory.path() + "/zero.img";
        std::ofstream stream(zero, std::ios::binary);
        std::vector<char> zeros(4096, 0);
        stream.write(zeros.data(), static_cast<std::streamsize>(zeros.size()));
    }
    CFS_CHECK_THROWS(cfs::MmapVolume(directory.path() + "/zero.img"), cfs::error::not_even_a_cfs_filesystem);
}

CFS_TEST(volume_block_lock_serialises_writers)
{
    cfs::test::TempVolume disk(1024 * 1024);
    cfs::MmapVolume volume(disk.path());
    std::atomic<int> in_critical_section{ 0 };
    std::atomic<int> overlaps{ 0 };
    auto worker = [&volume, &in_critical_section, &overlaps] {
        for (int i = 0; i < 200; ++i) {
            auto guard = volume.lock(2);
            if (in_critical_section.fetch_add(1) != 0) ++overlaps;
            guard.mutable_data()[0] = static_cast<char>(i);
            std::this_thread::yield();
            in_critical_section.fetch_sub(1);
        }
    };
    std::thread first(worker), second(worker);
    first.join();
    second.join();
    CFS_CHECK_EQ(overlaps.load(), 0);
}

CFS_TEST_MAIN()
