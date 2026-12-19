#include "test_framework.h"
#include "test_fixtures.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "block_attribute_table.h"
#include "filesystem.h"
#include "maintenance.h"
#include "memory_volume.h"
#include "volume.h"

using namespace cfs;

namespace
{
    constexpr std::uint64_t memory_volume_size = 8ull * 1024 * 1024;

    std::vector<char> read_image(const std::string & path)
    {
        std::ifstream stream(path, std::ios::binary | std::ios::ate);
        if (!stream) throw std::runtime_error("cannot open seed image");
        const std::streamsize size = stream.tellg();
        stream.seekg(0);
        std::vector<char> bytes(static_cast<std::size_t>(size));
        if (!stream.read(bytes.data(), size)) throw std::runtime_error("cannot read seed image");
        return bytes;
    }

    std::unique_ptr<FileSystem> make_memory_filesystem()
    {
        cfs::test::TempVolume disk(memory_volume_size);
        return std::make_unique<FileSystem>(std::make_unique<MemoryVolume>(read_image(disk.path())));
    }

    std::string read_text(FileSystem & fs, const std::string & path)
    {
        cfs::stat metadata{};
        const int stat_rc = fs.do_getattr(path, &metadata);
        if (stat_rc != 0) throw std::runtime_error("getattr failed for " + path);
        std::string text(static_cast<std::size_t>(metadata.st_size), '\0');
        if (text.empty()) return text;
        const int read_rc = fs.do_read(path, text.data(), text.size(), 0);
        if (read_rc != static_cast<int>(text.size())) throw std::runtime_error("read failed for " + path);
        return text;
    }

    bool contains(const std::vector<std::string> & entries, const std::string & name)
    {
        return std::find(entries.begin(), entries.end(), name) != entries.end();
    }
}

CFS_TEST(snapshot_multiple_generations_and_rollback_on_memory)
{
    auto fs = make_memory_filesystem();
    CFS_CHECK_EQ(fs->do_create("/file", 0644), 0);
    CFS_CHECK_EQ(fs->do_write("/file", "version 1", 9, 0), 9);
    CFS_CHECK_EQ(fs->do_snapshot("s1"), 0);
    CFS_CHECK_EQ(SnapshotMaintenance(*fs).check().status_mismatches, std::uint64_t(0));

    CFS_CHECK_EQ(fs->do_write("/file", "version 2", 9, 0), 9);
    CFS_CHECK_EQ(fs->do_snapshot("s2"), 0);
    CFS_CHECK_EQ(SnapshotMaintenance(*fs).check().status_mismatches, std::uint64_t(0));

    CFS_CHECK_EQ(fs->do_write("/file", "version 3", 9, 0), 9);
    CFS_CHECK_EQ(read_text(*fs, "/file"), std::string("version 3"));
    CFS_CHECK_EQ(read_text(*fs, "/s1/file"), std::string("version 1"));
    CFS_CHECK_EQ(read_text(*fs, "/s2/file"), std::string("version 2"));

    CFS_CHECK_EQ(fs->do_rollback("s1"), 0);
    CFS_CHECK_EQ(SnapshotMaintenance(*fs).check().status_mismatches, std::uint64_t(0));
    CFS_CHECK_EQ(read_text(*fs, "/file"), std::string("version 1"));
    std::vector<std::string> entries;
    CFS_CHECK_EQ(fs->do_readdir("/", entries), 0);
    CFS_CHECK(contains(entries, "s1"));
    CFS_CHECK(contains(entries, "s2"));
    CFS_CHECK_EQ(read_text(*fs, "/s2/file"), std::string("version 2"));

    CFS_CHECK_EQ(fs->do_write("/file", "version 4", 9, 0), 9);
    CFS_CHECK_EQ(read_text(*fs, "/s1/file"), std::string("version 1"));
    CFS_CHECK_EQ(read_text(*fs, "/file"), std::string("version 4"));
}

CFS_TEST(snapshot_maintenance_delete_uses_ownership_and_keeps_other_snapshots)
{
    auto fs = make_memory_filesystem();
    CFS_CHECK_EQ(fs->do_create("/file", 0644), 0);
    CFS_CHECK_EQ(fs->do_write("/file", "one", 3, 0), 3);
    CFS_CHECK_EQ(fs->do_snapshot("s1"), 0);
    CFS_CHECK_EQ(fs->do_write("/file", "two", 3, 0), 3);
    CFS_CHECK_EQ(fs->do_snapshot("s2"), 0);
    CFS_CHECK_EQ(fs->do_write("/file", "three", 5, 0), 5);

    SnapshotMaintenance maintenance(*fs);
    CFS_CHECK_EQ(maintenance.delete_snapshot("missing"), -ENOENT);
    CFS_CHECK_EQ(maintenance.delete_snapshot("file"), -EINVAL);
    CFS_CHECK_EQ(maintenance.delete_snapshot("s2"), 0);

    cfs::stat removed{};
    CFS_CHECK_EQ(fs->do_getattr("/s2", &removed), -ENOENT);
    std::vector<std::string> entries;
    CFS_CHECK_EQ(fs->do_readdir("/", entries), 0);
    CFS_CHECK(contains(entries, "s1"));
    CFS_CHECK(!contains(entries, "s2"));
    CFS_CHECK_EQ(read_text(*fs, "/s1/file"), std::string("one"));
    CFS_CHECK_EQ(read_text(*fs, "/file"), std::string("three"));

    const auto report = maintenance.check();
    CFS_CHECK(report.ok());
    CFS_CHECK_EQ(report.unreferenced_blocks, std::uint64_t(0));
    CFS_CHECK_EQ(report.status_mismatches, std::uint64_t(0));

    CFS_CHECK_EQ(maintenance.delete_snapshot("s1"), 0);
    CFS_CHECK_EQ(maintenance.delete_snapshot("s1"), -ENOENT);
    CFS_CHECK_EQ(read_text(*fs, "/file"), std::string("three"));
    CFS_CHECK(maintenance.check().ok());
}

CFS_TEST(snapshot_maintenance_repairs_status_and_allocation)
{
    auto fs = make_memory_filesystem();
    CFS_CHECK_EQ(fs->do_create("/file", 0644), 0);
    CFS_CHECK_EQ(fs->do_write("/file", "before", 6, 0), 6);
    CFS_CHECK_EQ(fs->do_snapshot("s1"), 0);
    CFS_CHECK_EQ(fs->do_write("/file", "after!", 6, 0), 6);

    SnapshotMaintenance maintenance(*fs);
    auto report = maintenance.repair();
    CFS_CHECK(report.ok() || report.repaired_blocks > 0);
    CFS_CHECK(maintenance.check().ok());
    report = maintenance.check();
    CFS_CHECK_EQ(report.unreferenced_blocks, std::uint64_t(0));
    CFS_CHECK_EQ(report.missing_allocations, std::uint64_t(0));
    CFS_CHECK_EQ(report.status_mismatches, std::uint64_t(0));
    CFS_CHECK_EQ(report.reachable_blocks, report.allocated_blocks);

    // Introduce a logically wrong but validly sealed status through the
    // metadata API (a raw bit flip is now an EIO-level page-checksum error).
    {
        BlockAttributeTable attributes(&fs->volume());
        attributes.set<BlockStatusField>(1, BlockStatus::Reserved);
    }
    CFS_CHECK(maintenance.check().status_mismatches > 0);
    CFS_CHECK(maintenance.repair().repaired_blocks > 0);
    CFS_CHECK(maintenance.check().ok());
    CFS_CHECK_EQ(read_text(*fs, "/file"), std::string("after!"));
    CFS_CHECK_EQ(read_text(*fs, "/s1/file"), std::string("before"));
}

CFS_TEST(snapshot_entry_mutations_require_maintenance)
{
    for (int operation = 0; operation < 4; ++operation) {
        auto fs = make_memory_filesystem();
        CFS_CHECK_EQ(fs->do_snapshot("snap"), 0);
        CFS_CHECK_EQ(fs->do_mkdir("/dir", 0755), 0);
        switch (operation) {
        case 0: CFS_CHECK_EQ(fs->do_unlink("/snap"), -EROFS); break;
        case 1: CFS_CHECK_EQ(fs->do_rmdir("/snap"), -EROFS); break;
        case 2: CFS_CHECK_EQ(fs->do_rename("/snap", "/dir/sub", 0), -EROFS); break;
        case 3: CFS_CHECK_EQ(fs->do_rename("/dir", "/snap", 1), -EROFS); break;
        }
        CFS_CHECK_EQ(SnapshotMaintenance(*fs).delete_snapshot("snap"), 0);
        cfs::stat st{};
        CFS_CHECK_EQ(fs->do_getattr("/dir", &st), 0);
    }
}

CFS_TEST(snapshot_rollback_requires_snapshot)
{
    auto fs = make_memory_filesystem();
    CFS_CHECK_EQ(fs->do_mkdir("/dir", 0755), 0);
    CFS_CHECK_EQ(fs->do_rollback("dir"), -EINVAL);
    cfs::stat st{};
    CFS_CHECK_EQ(fs->do_getattr("/dir", &st), 0);
}

CFS_TEST(snapshot_names_are_single_path_components)
{
    for (const auto & name : {"", ".", "..", "bad/name"}) {
        auto fs = make_memory_filesystem();
        CFS_CHECK_EQ(fs->do_snapshot(name), -EINVAL);
    }
}

CFS_TEST(snapshot_rejects_embedded_null)
{
    auto fs = make_memory_filesystem();
    CFS_CHECK_EQ(fs->do_snapshot(std::string("a\0b", 3)), -EINVAL);
}

CFS_TEST(snapshot_maintenance_counts_new_inodes)
{
    auto fs = make_memory_filesystem();
    CFS_CHECK_EQ(fs->do_mkdir("/dir", 0755), 0);
    CFS_CHECK_EQ(fs->do_create("/dir/file", 0644), 0);
    const auto stats = fs->do_fstat();
    const auto report = SnapshotMaintenance(*fs).check();
    // f_bfree reflects only allocator-free bits. Still-unreclaimed CoW blocks
    // are occupied, and are reported separately rather than as free space.
    CFS_CHECK_EQ(stats.f_blocks - stats.f_bfree, report.allocated_blocks);
    CFS_CHECK_EQ(stats.f_bfree, stats.f_blocks - report.allocated_blocks);
    CFS_CHECK_EQ(report.allocated_blocks - report.reachable_blocks, report.unreferenced_blocks);
    CFS_CHECK_EQ(fs->space_info().reclaimable_blocks, report.unreferenced_blocks);
    CFS_CHECK_EQ(fs->do_flush(), 0);
    CFS_CHECK_EQ(fs->do_fstat().f_bfree, stats.f_blocks - report.reachable_blocks);
}

CFS_TEST_MAIN()
