#include "test_framework.h"
#include "test_fixtures.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

#include "filesystem.h"
#include "format.h"
#include "maintenance.h"
#include "mapped_file.h"
#include "memory_volume.h"
#include "mmap_volume.h"
#include "volume.h"

using namespace cfs;

namespace
{
    std::vector<char> read_image(const std::string & path)
    {
        std::ifstream stream(path, std::ios::binary | std::ios::ate);
        if (!stream) throw std::runtime_error("cannot open image");
        const std::streamsize size = stream.tellg();
        stream.seekg(0);
        std::vector<char> bytes(static_cast<std::size_t>(size));
        if (!stream.read(bytes.data(), size)) throw std::runtime_error("cannot read image");
        return bytes;
    }

    std::string read_file(FileSystem & fs, const std::string & path)
    {
        cfs::stat metadata{};
        if (fs.do_getattr(path, &metadata) != 0) return {};
        std::string result(static_cast<std::size_t>(metadata.st_size), '\0');
        if (fs.do_read(path, result.data(), result.size(), 0) != static_cast<int>(result.size())) return {};
        return result;
    }

    uint64_t ceil_div(const uint64_t value, const uint64_t divisor)
    {
        return value / divisor + (value % divisor != 0 ? 1 : 0);
    }
}

CFS_TEST(format_solver_takes_the_largest_data_region_that_fits)
{
    test::TempDirectory directory;
    const std::string path = directory.path() + "/layout.img";
    const uint64_t total_bytes = 2 * 1024 * 1024;
    const uint64_t block_size = 512;
    const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600);
    CFS_CHECK(fd >= 0);
    if (fd >= 0) {
        CFS_CHECK_EQ(::ftruncate(fd, static_cast<off_t>(total_bytes)), 0);
        ::close(fd);
    }

    const uint64_t requested_journal = 100;
    io::MappedFile image(path);
    const auto report = cfs::make_cfs(image.data(), image.size(), block_size, "layout", requested_journal);
    image.sync(0, image.size());
    image.barrier();
    const uint64_t total_blocks = total_bytes / block_size;
    const uint64_t body = total_blocks - cfs_header_copies;
    auto metadata_blocks = [&](const uint64_t data_blocks) {
        const uint64_t bitmap = ceil_div(data_blocks, block_size * 8);
        const uint64_t attributes = ceil_div(data_blocks * sizeof(BlockAttribute), block_size);
        const uint64_t seals = ceil_div(attributes * sizeof(AttributePageSeal), block_size);
        return 2 * bitmap + attributes + seals;
    };
    CFS_CHECK(report.data_blocks > 0);
    CFS_CHECK_EQ(report.requested_journal_blocks, requested_journal);
    CFS_CHECK(report.journal_blocks >= requested_journal);
    CFS_CHECK_EQ(report.journal_blocks, body - report.data_blocks - metadata_blocks(report.data_blocks));
    CFS_CHECK(metadata_blocks(report.data_blocks) + report.data_blocks <= body - requested_journal);
    CFS_CHECK(metadata_blocks(report.data_blocks + 1) + report.data_blocks + 1
        > body - requested_journal);
    CFS_CHECK_EQ(report.payload_blocks, report.journal_blocks - cfs_journal_header_blocks);
    CFS_CHECK_EQ(report.max_transaction_blocks,
        report.payload_blocks * block_size / (block_size + sizeof(uint64_t)));

    CFS_CHECK_THROWS(cfs::make_cfs(image.data(), image.size(), block_size, "bad-budget", cfs_journal_header_blocks),
                     cfs::error::invalid_argument);
}

CFS_TEST(failed_capacity_rejection_rolls_back_the_whole_operation)
{
    test::TempVolume disk(8 * 1024 * 1024, 512, "rollback", 512);
    {
        FileSystem fs(std::make_unique<MmapVolume>(disk.path()));
        CFS_CHECK_EQ(fs.do_create("/file", 0644), 0);
        CFS_CHECK_EQ(fs.do_write("/file", "before", 6, 0), 6);
        CFS_CHECK_EQ(fs.do_flush(), 0);
        const auto before_stats = fs.do_fstat();
        const auto before_space = fs.space_info();
        std::vector<char> too_large(512 * 1024, 'Z');
        CFS_CHECK_EQ(fs.do_write("/file", too_large.data(), too_large.size(), 0), -ENOSPC);

        CFS_CHECK(!fs.volume().is_unavailable());
        CFS_CHECK_EQ(read_file(fs, "/file"), std::string("before"));
        const auto after_stats = fs.do_fstat();
        const auto after_space = fs.space_info();
        CFS_CHECK_EQ(after_stats.f_bfree, before_stats.f_bfree);
        CFS_CHECK_EQ(after_space.allocated_blocks, before_space.allocated_blocks);
        CFS_CHECK_EQ(after_space.reclaimable_blocks, before_space.reclaimable_blocks);
        CFS_CHECK(SnapshotMaintenance(fs).check().ok());

        // The next successful operation must persist only its own changes;
        // debris from the rejected write must not be committed with it.
        CFS_CHECK_EQ(fs.do_write("/file", "ok", 2, 0), 2);
        CFS_CHECK_EQ(read_file(fs, "/file"), std::string("okfore"));
    }
    {
        FileSystem reopened(std::make_unique<MmapVolume>(disk.path()));
        CFS_CHECK_EQ(read_file(reopened, "/file"), std::string("okfore"));
        CFS_CHECK_EQ(reopened.do_flush(), 0);
        CFS_CHECK(SnapshotMaintenance(reopened).check().ok());
    }
}

CFS_TEST(allocation_failure_rolls_back_allocation_and_metadata_changes)
{
    test::TempVolume disk(1024 * 1024, 512, "enospc");
    std::vector<char> bytes = read_image(disk.path());
    FileSystem fs(std::make_unique<MemoryVolume>(std::move(bytes)));
    CFS_CHECK_EQ(fs.do_create("/file", 0644), 0);
    CFS_CHECK_EQ(fs.do_write("/file", "small", 5, 0), 5);
    CFS_CHECK_EQ(fs.do_flush(), 0);
    const auto before_stats = fs.do_fstat();
    std::vector<char> too_large(2 * 1024 * 1024, 'Q');
    CFS_CHECK_EQ(fs.do_write("/file", too_large.data(), too_large.size(), 0), -ENOSPC);
    CFS_CHECK(!fs.volume().is_unavailable());
    CFS_CHECK_EQ(read_file(fs, "/file"), std::string("small"));
    CFS_CHECK_EQ(fs.do_fstat().f_bfree, before_stats.f_bfree);
    CFS_CHECK(SnapshotMaintenance(fs).check().ok());
    CFS_CHECK_EQ(fs.do_write("/file", "ok", 2, 0), 2);
    CFS_CHECK_EQ(read_file(fs, "/file"), std::string("okall"));
}

CFS_TEST(image_is_exclusively_owned_until_the_volume_is_closed)
{
    test::TempVolume disk(2 * 1024 * 1024, 512, "ownership");
    {
        MmapVolume first(disk.path());
        CFS_CHECK_THROWS(MmapVolume(disk.path()), cfs::error::FileOpenError);
    }
    {
        MmapVolume reopened(disk.path());
        CFS_CHECK_THROWS(MmapVolume(disk.path()), cfs::error::FileOpenError);
    }
    MmapVolume final_owner(disk.path());
}

CFS_TEST(online_reclamation_sustains_repeated_overwrites_without_snapshots)
{
    test::TempVolume disk(1024 * 1024, 512, "reclaim");
    std::vector<char> bytes = read_image(disk.path());
    FileSystem fs(std::make_unique<MemoryVolume>(std::move(bytes)));
    CFS_CHECK_EQ(fs.do_create("/hot", 0644), 0);
    std::vector<char> payload(4096, 0);
    for (int iteration = 0; iteration < 180; ++iteration) {
        std::fill(payload.begin(), payload.end(), static_cast<char>('A' + iteration % 26));
        const int written = fs.do_write("/hot", payload.data(), payload.size(), 0);
        if (written != static_cast<int>(payload.size())) {
            std::ostringstream message;
            message << "overwrite iteration " << iteration << " returned " << written;
            test::fail(__FILE__, __LINE__, message.str());
            break;
        }
    }
    CFS_CHECK_EQ(read_file(fs, "/hot"), std::string(payload.begin(), payload.end()));
    CFS_CHECK_EQ(fs.do_flush(), 0);
    auto report = SnapshotMaintenance(fs).check();
    if (!report.ok()) {
        std::ostringstream message;
        message << "after overwrites: unreferenced=" << report.unreferenced_blocks
                << " missing=" << report.missing_allocations
                << " status=" << report.status_mismatches
                << " snapshot_mismatch=" << report.snapshot_bitmap_mismatches
                << " allocated=" << report.allocated_blocks
                << " reachable=" << report.reachable_blocks;
        test::fail(__FILE__, __LINE__, message.str());
    }
    CFS_CHECK_EQ(fs.do_write("/hot", payload.data(), payload.size(), 0), static_cast<int>(payload.size()));
    CFS_CHECK_EQ(fs.do_flush(), 0);
    report = SnapshotMaintenance(fs).check();
    CFS_CHECK(report.ok());
}

CFS_TEST(reclamation_keeps_the_entire_fallback_bank_tree)
{
    test::TempVolume disk(1024 * 1024, 512, "fallback");
    {
        FileSystem fs(std::make_unique<MmapVolume>(disk.path()));
        CFS_CHECK_EQ(fs.do_create("/file", 0644), 0);
        CFS_CHECK_EQ(fs.do_write("/file", "old", 3, 0), 3);
        CFS_CHECK_EQ(fs.do_flush(), 0);
        CFS_CHECK_EQ(fs.do_write("/file", "new", 3, 0), 3);
        CFS_CHECK_EQ(fs.do_flush(), 0);
        CFS_CHECK(fs.volume().retained_root_pointers().size() >= 2);
    }

    std::vector<char> image = read_image(disk.path());
    const auto * initial = reinterpret_cast<const Superblock *>(image.data());
    const auto block_size = initial->static_info.block_size;
    const auto blocks = initial->static_info.blocks;
    uint64_t newest_generation = 0;
    uint64_t newest_bank = 0;
    for (uint64_t bank = 0; bank < cfs_header_banks; ++bank) {
        for (uint64_t slot = 0; slot < cfs_header_copies_per_bank; ++slot) {
            Superblock copy{};
            const uint64_t block = header_copy_block(bank, slot, blocks);
            std::memcpy(&copy, image.data() + block * block_size, sizeof(copy));
            if (copy.magic == cfs_magic_number && copy.generation >= newest_generation) {
                newest_generation = copy.generation;
                newest_bank = bank;
            }
        }
    }
    // Torn newest bank: only the previous generation's complete tree is
    // available, and reclamation above had to keep all of its blocks alive.
    for (uint64_t slot = 0; slot < cfs_header_copies_per_bank; ++slot) {
        const uint64_t block = header_copy_block(newest_bank, slot, blocks);
        image[block * block_size] ^= 0x7f;
    }
    {
        FileSystem fallback(std::make_unique<MemoryVolume>(std::move(image)));
        CFS_CHECK_EQ(read_file(fallback, "/file"), std::string("old"));
    }
}

CFS_TEST(space_report_separates_allocatable_free_and_reclaimable_blocks)
{
    test::TempVolume disk(8 * 1024 * 1024, 512, "space");
    std::vector<char> bytes = read_image(disk.path());
    FileSystem fs(std::make_unique<MemoryVolume>(std::move(bytes)));
    CFS_CHECK_EQ(fs.do_create("/file", 0644), 0);
    CFS_CHECK_EQ(fs.do_write("/file", "one", 3, 0), 3);
    CFS_CHECK_EQ(fs.do_write("/file", "two", 3, 0), 3);
    CFS_CHECK_EQ(fs.do_write("/file", "six", 3, 0), 3);

    const auto report = SnapshotMaintenance(fs).check();
    const auto space = fs.space_info();
    CFS_CHECK(space.ownership_verified);
    CFS_CHECK_EQ(space.total_blocks, report.data_blocks);
    CFS_CHECK_EQ(space.allocated_blocks, report.allocated_blocks);
    CFS_CHECK_EQ(space.free_blocks, report.data_blocks - report.allocated_blocks);
    CFS_CHECK_EQ(space.reclaimable_blocks, report.unreferenced_blocks);
    CFS_CHECK(space.reclaimable_blocks > 0);
    const auto stats = fs.do_fstat();
    CFS_CHECK_EQ(stats.f_bfree, space.free_blocks);
    CFS_CHECK_EQ(stats.f_bavail, space.free_blocks);

    CFS_CHECK_EQ(fs.do_flush(), 0);
    const auto reclaimed = fs.space_info();
    CFS_CHECK(reclaimed.ownership_verified);
    CFS_CHECK(reclaimed.free_blocks > space.free_blocks);
    CFS_CHECK_EQ(reclaimed.reclaimable_blocks, std::uint64_t(0));
    CFS_CHECK_EQ(fs.do_fstat().f_bfree, reclaimed.free_blocks);
}

CFS_TEST(snapshot_pressure_reuses_space_and_preserves_both_generations)
{
    for (const uint64_t block_size : {512, 4096}) {
        test::TempVolume disk(2048 * block_size, block_size, "pressure", 160);
        FileSystem fs(std::make_unique<MemoryVolume>(read_image(disk.path())));
        CFS_CHECK_EQ(fs.do_create("/hot", 0644), 0);
        CFS_CHECK_EQ(fs.do_write("/hot", "first", 5, 0), 5);
        CFS_CHECK_EQ(fs.do_snapshot("a"), 0);
        CFS_CHECK_EQ(fs.do_write("/hot", "other", 5, 0), 5);
        CFS_CHECK_EQ(fs.do_snapshot("b"), 0);

        auto free = fs.do_fstat().f_bfree;
        unsigned passes = 0;
        std::string payload(12 * block_size, 'x');
        for (int i = 0; i < 150; ++i) {
            payload.front() = static_cast<char>(i);
            CFS_CHECK_EQ(fs.do_write("/hot", payload.data(), payload.size(), 0), static_cast<int>(payload.size()));
            const auto now = fs.do_fstat().f_bfree;
            if (now > free) {
                ++passes;
                CFS_CHECK_EQ(read_file(fs, "/a/hot"), std::string("first"));
                CFS_CHECK_EQ(read_file(fs, "/b/hot"), std::string("other"));
                CFS_CHECK(read_file(fs, "/hot") == payload);
            }
            free = now;
        }
        CFS_CHECK(passes >= 2);
        CFS_CHECK_EQ(fs.do_rollback("a"), 0);
        CFS_CHECK_EQ(fs.do_flush(), 0);
        CFS_CHECK_EQ(read_file(fs, "/hot"), std::string("first"));
        CFS_CHECK_EQ(read_file(fs, "/b/hot"), std::string("other"));
        CFS_CHECK(SnapshotMaintenance(fs).check().ok());
    }
}

CFS_TEST(snapshot_capacity_rejection_preserves_prior_generation)
{
    test::TempVolume disk(1024 * 1024, 512, "capacity", 102);
    {
        FileSystem fs(std::make_unique<MmapVolume>(disk.path()));
        CFS_CHECK_EQ(fs.do_create("/hot", 0644), 0);
        CFS_CHECK_EQ(fs.do_write("/hot", "first", 5, 0), 5);
        CFS_CHECK_EQ(fs.do_snapshot("a"), 0);
        CFS_CHECK_EQ(fs.do_write("/hot", "other", 5, 0), 5);
        const auto before = fs.space_info();
        CFS_CHECK_EQ(fs.do_snapshot("b"), -ENOSPC);
        CFS_CHECK_EQ(fs.space_info().free_blocks, before.free_blocks);
        CFS_CHECK_EQ(read_file(fs, "/hot"), std::string("other"));
        CFS_CHECK_EQ(fs.do_write("/hot", "later", 5, 0), 5);
    }
    FileSystem fs(std::make_unique<MmapVolume>(disk.path()));
    cfs::stat metadata{};
    CFS_CHECK_EQ(fs.do_getattr("/b", &metadata), -ENOENT);
    CFS_CHECK_EQ(read_file(fs, "/a/hot"), std::string("first"));
    CFS_CHECK_EQ(read_file(fs, "/hot"), std::string("later"));
    CFS_CHECK_EQ(fs.do_flush(), 0);
    CFS_CHECK(SnapshotMaintenance(fs).check().ok());
}

CFS_TEST_MAIN()
