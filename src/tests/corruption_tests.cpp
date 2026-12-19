#include "test_framework.h"
#include "test_fixtures.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "block_attribute_table.h"
#include "filesystem.h"
#include "mmap_volume.h"
#include "utils.h"

using namespace cfs;

namespace
{
    std::string read_victim(FileSystem & fs, const std::string & path)
    {
        cfs::stat metadata{};
        if (fs.do_getattr(path, &metadata) != 0) return {};
        std::string buffer(static_cast<std::size_t>(metadata.st_size), '\0');
        if (buffer.empty()) return buffer;
        if (fs.do_read(path, buffer.data(), buffer.size(), 0) != static_cast<int>(buffer.size())) return {};
        return buffer;
    }

    std::uint64_t find_block_with_payload(
        FileSystem & fs, const std::string & payload, const std::uint64_t scan_blocks)
    {
        const auto & info = fs.volume().static_info_;
        for (std::uint64_t block = info.data_table_start; block < info.data_table_start + scan_blocks; ++block) {
            const auto guard = fs.volume().lock(block);
            if (std::search(guard.data(), guard.data() + guard.size(),
                    payload.data(), payload.data() + payload.size()) != guard.data() + guard.size()) {
                return block;
            }
        }
        return UINT64_MAX;
    }
}

CFS_TEST(silent_data_corruption_latches_eio_for_every_reader_and_writer)
{
    cfs::test::TempVolume disk(8ull * 1024 * 1024);
    const std::string payload = "silent-data-corruption-payload-0123456789";
    const std::string unaffected = "unaffected-file-content";
    std::string expected_unaffected;

    {
        FileSystem fs(std::make_unique<MmapVolume>(disk.path()));
        CFS_CHECK_EQ(fs.do_create("/victim", 0644), 0);
        CFS_CHECK_EQ(fs.do_write("/victim", payload.data(), payload.size(), 0),
            static_cast<int>(payload.size()));
        CFS_CHECK_EQ(fs.do_create("/other", 0644), 0);
        CFS_CHECK_EQ(fs.do_write("/other", unaffected.data(), unaffected.size(), 0),
            static_cast<int>(unaffected.size()));
        CFS_CHECK_EQ(fs.do_flush(), 0);
        expected_unaffected = read_victim(fs, "/other");
        CFS_CHECK_EQ(expected_unaffected, unaffected);
        CFS_CHECK(!fs.volume().is_corrupted());

        const auto data_blocks = fs.volume().static_info_.data_table_end
            - fs.volume().static_info_.data_table_start;
        const std::uint64_t victim_block = find_block_with_payload(fs, payload, data_blocks);
        CFS_CHECK(victim_block != UINT64_MAX);
        {
            // Emulate a silent bit flip in the staged home block. Its attribute
            // checksum still describes the original bytes.
            auto guard = fs.volume().lock(victim_block);
            guard.mutable_data()[0] ^= static_cast<char>(0x5a);
        }

        std::vector<char> buffer(payload.size());
        CFS_CHECK_EQ(fs.do_read("/victim", buffer.data(), buffer.size(), 0), -EIO);
        CFS_CHECK(fs.volume().is_corrupted());

        // The poison is volume-wide, including operations that never read the
        // damaged block, and it survives all later calls.
        char other_buffer[64]{};
        CFS_CHECK_EQ(fs.do_read("/other", other_buffer, sizeof(other_buffer), 0), -EIO);
        CFS_CHECK_EQ(fs.do_write("/other", payload.data(), payload.size(), 0), -EIO);
        cfs::stat stat_after{};
        CFS_CHECK_EQ(fs.do_getattr("/other", &stat_after), -EIO);
        std::vector<std::string> entries;
        CFS_CHECK_EQ(fs.do_readdir("/", entries), -EIO);
        CFS_CHECK_EQ(fs.do_open("/victim"), -EIO);
        CFS_CHECK_EQ(fs.do_flush(), -EIO);
        CFS_CHECK_EQ(fs.do_snapshot("never"), -EIO);

        std::atomic<int> unexpected{0};
        std::vector<std::thread> readers;
        for (int t = 0; t < 4; ++t) {
            readers.emplace_back([&fs, &unexpected, &payload] {
                for (int i = 0; i < 32; ++i) {
                    char buffer[8]{};
                    if (fs.do_read("/other", buffer, sizeof(buffer), 0) != -EIO) ++unexpected;
                    if (fs.do_write("/other", payload.data(), 1, 0) != -EIO) ++unexpected;
                }
            });
        }
        for (auto & thread : readers) thread.join();
        CFS_CHECK_EQ(unexpected.load(), 0);
    }

    // The corrupted staged page was never committed after the poison latched.
    FileSystem reopened(std::make_unique<MmapVolume>(disk.path()));
    CFS_CHECK(!reopened.volume().is_corrupted());
    CFS_CHECK_EQ(read_victim(reopened, "/victim"), payload);
    CFS_CHECK_EQ(read_victim(reopened, "/other"), unaffected);
}

CFS_TEST(silent_inode_corruption_poisons_before_metadata_can_be_used)
{
    cfs::test::TempVolume disk(8ull * 1024 * 1024);
    const std::string payload = "inode-metadata-must-be-verified";
    std::uint64_t inode_index = 0;
    {
        FileSystem fs(std::make_unique<MmapVolume>(disk.path()));
        CFS_CHECK_EQ(fs.do_create("/victim", 0644), 0);
        CFS_CHECK_EQ(fs.do_write("/victim", payload.data(), payload.size(), 0),
            static_cast<int>(payload.size()));
        CFS_CHECK_EQ(fs.do_flush(), 0);
        cfs::stat metadata{};
        CFS_CHECK_EQ(fs.do_getattr("/victim", &metadata), 0);
        inode_index = metadata.st_ino;
        CFS_CHECK(inode_index != 0);

        {
            auto guard = fs.volume().lock(
                fs.volume().static_info_.data_table_start + inode_index);
            guard.mutable_data()[0] ^= static_cast<char>(0x01);
        }

        cfs::stat output{};
        CFS_CHECK_EQ(fs.do_getattr("/victim", &output), -EIO);
        CFS_CHECK(fs.volume().is_corrupted());
        char buffer[8]{};
        CFS_CHECK_EQ(fs.do_read("/victim", buffer, sizeof(buffer), 0), -EIO);
        CFS_CHECK_EQ(fs.do_write("/victim", payload.data(), 1, 0), -EIO);
        CFS_CHECK_EQ(fs.do_getattr("/", &output), -EIO);
    }

    FileSystem reopened(std::make_unique<MmapVolume>(disk.path()));
    CFS_CHECK(!reopened.volume().is_corrupted());
    CFS_CHECK_EQ(read_victim(reopened, "/victim"), payload);
}

CFS_TEST(silent_root_corruption_is_caught_by_statfs_and_poisons_the_volume)
{
    cfs::test::TempVolume disk(8ull * 1024 * 1024);
    FileSystem fs(std::make_unique<MmapVolume>(disk.path()));
    CFS_CHECK_EQ(fs.do_flush(), 0);
    const std::uint64_t root_inode = fs.volume().header.get_info<RootInodePointerField>();
    {
        auto guard = fs.volume().lock(fs.volume().static_info_.data_table_start + root_inode);
        guard.mutable_data()[0] ^= static_cast<char>(0x02);
    }

    // do_fstat is noexcept and has no errno channel; it must still catch the
    // detected corruption, latch the poison and return zeroed statistics.
    const auto stats = fs.do_fstat();
    CFS_CHECK(fs.volume().is_corrupted());
    CFS_CHECK_EQ(stats.f_blocks, std::uint64_t(0));
    cfs::stat metadata{};
    CFS_CHECK_EQ(fs.do_getattr("/", &metadata), -EIO);
    CFS_CHECK_EQ(fs.do_write("/new", "x", 1, 0), -EIO);
}

CFS_TEST(sealed_zero_checksum_cannot_bypass_block_verification)
{
    cfs::test::TempVolume disk(8ull * 1024 * 1024);
    {
        FileSystem fs(std::make_unique<MmapVolume>(disk.path()));
        CFS_CHECK_EQ(fs.do_create("/file", 0644), 0);
        CFS_CHECK_EQ(fs.do_flush(), 0);
        const uint64_t root = fs.volume().header.get_info<RootInodePointerField>();
        uint32_t actual = 0;
        {
            const auto guard = fs.volume().lock(fs.volume().static_info_.data_table_start + root);
            actual = utils::arithmetic::hash22(
                reinterpret_cast<const uint8_t *>(guard.data()), guard.size());
        }
        CFS_CHECK(actual != 0);

        // A logically changed, validly sealed attribute page says "sealed with
        // checksum zero". That value must still be verified, not interpreted
        // as a fresh allocation that may be sealed on access.
        {
            BlockAttributeTable attributes(&fs.volume());
            attributes.set<BlockChecksumField>(root, 0);
            CFS_CHECK_EQ(attributes.get<BlockChecksumSealedField>(root), uint32_t(1));
        }
        CFS_CHECK_EQ(fs.do_fstat().f_blocks, std::uint64_t(0));
        CFS_CHECK(fs.volume().is_corrupted());
    }
    FileSystem reopened(std::make_unique<MmapVolume>(disk.path()));
    CFS_CHECK(!reopened.volume().is_corrupted());
    cfs::stat metadata{};
    CFS_CHECK_EQ(reopened.do_getattr("/file", &metadata), 0);
}

CFS_TEST(silent_attribute_page_damage_including_snapshot_flag_is_detected)
{
    cfs::test::TempVolume disk(8ull * 1024 * 1024);
    {
        FileSystem fs(std::make_unique<MmapVolume>(disk.path()));
        CFS_CHECK_EQ(fs.do_create("/file", 0644), 0);
        CFS_CHECK_EQ(fs.do_snapshot("snap"), 0);
        CFS_CHECK_EQ(fs.do_flush(), 0);
        cfs::stat snapshot_metadata{};
        CFS_CHECK_EQ(fs.do_getattr("/snap", &snapshot_metadata), 0);
        const auto & info = fs.volume().static_info_;
        const uint64_t byte = snapshot_metadata.st_ino * sizeof(BlockAttribute);
        {
            auto guard = fs.volume().lock(info.data_block_attribute_table_start
                + byte / info.block_size);
            // Flip one of the SnapshotEntryPoint status bits without updating
            // the independent attribute-page seal.
            guard.mutable_data()[byte % info.block_size] ^= static_cast<char>(0x01);
        }
        std::vector<std::string> entries;
        CFS_CHECK_EQ(fs.do_readdir("/", entries), -EIO);
        CFS_CHECK(fs.volume().is_corrupted());
        CFS_CHECK_EQ(fs.do_getattr("/snap", &snapshot_metadata), -EIO);
    }
    FileSystem reopened(std::make_unique<MmapVolume>(disk.path()));
    CFS_CHECK(!reopened.volume().is_corrupted());
    cfs::stat restored{};
    CFS_CHECK_EQ(reopened.do_getattr("/snap", &restored), 0);
}

CFS_TEST(attribute_verification_failure_releases_the_entry_lock)
{
    test::TempVolume disk(1024 * 1024);
    test::VolumeStack stack(disk.path());
    {
        auto page = stack.volume.lock(stack.volume.static_info_.data_block_attribute_table_start);
        page.mutable_data()[0] ^= 1;
    }
    // A failed LockedEntry constructor must not leave the same index locked.
    for (int attempt = 0; attempt < 2; ++attempt) {
        CFS_CHECK_THROWS(stack.attributes.get<BlockTypeField>(0), error::silent_block_corruption);
    }
    CFS_CHECK(stack.volume.is_corrupted());
}

CFS_TEST_MAIN()
